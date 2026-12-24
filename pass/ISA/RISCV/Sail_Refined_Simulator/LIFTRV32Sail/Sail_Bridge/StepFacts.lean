/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: facts about `RV32_Arch_Model`'s step for a run invariant

A design repository that proves a core's runs equal Sail's model on its own platform states a run
invariant on `RV32_Arch_Model`'s machine (its platform, its `misa`, `mie`, the pc's alignment, no HTIF) and
shows that every step of such a machine is in the bridge's class (`StepSICCOff`) and that a step
that does not trap keeps the invariant. This module holds the facts about `RV32_Arch_Model` such a proof
needs, for any platform:

- **the decoder**: every 32-bit word decodes to a ClassS instruction (`decode_classS`), a load or
  store of width 1, 2 or 4 (`decode_width`); the words that decode to a CSR instruction or MRET
  (`sysW`, `decode_sysW`); a decoded 32-bit word is not compressed (`isC_decode`);
- **no step writes HTIF without `tohost`** (`try_step_htif_none`, and the chain below it);
- **`misa`, `mie` and the next pc through one instruction**: an instruction that is not a CSR
  instruction or MRET keeps `misa` and `mie` (`execute_csr_base`); with Zca off, one that retires
  leaves a next pc that is a multiple of 4 (`execute_nextPC_base`); `tick_clock` keeps them
  (`tick_clock_keep`);
- **the step of a 32-bit instruction** fetched from RAM with no interrupt pending
  (`arch_run_hart_active_base`), one that retires (`arch_try_step_retire`), and the driver's step
  after it (`driverStep_of_try`).

Built by lake only: it imports the Sail model (through `ClassCOff`).
-/
import LIFTRV32Sail.Sail_Bridge.ClassCOff

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open LIFTRV32Sail.RV32_Arch_Model

/-! ## Bits -/

/-- A multiple of 4 has bits 0 and 1 clear. -/
theorem bits_of_mod4 {x : BitVec 32} (h : x.toNat % 4 = 0) : x[0] = false ∧ x[1] = false := by
  constructor
  · rw [BitVec.getElem_eq_testBit_toNat]; simp [Nat.testBit, Nat.shiftRight_eq_div_pow]; omega
  · rw [BitVec.getElem_eq_testBit_toNat]; simp [Nat.testBit, Nat.shiftRight_eq_div_pow]; omega

/-- A word with bits 0 and 1 clear is a multiple of 4. -/
theorem mod4_of_bits {x : BitVec 32} (h0 : x[0] = false) (h1 : x[1] = false) : x.toNat % 4 = 0 := by
  rw [BitVec.getElem_eq_testBit_toNat] at h0 h1
  simp [Nat.testBit, Nat.shiftRight_eq_div_pow] at h0 h1
  omega

/-! ## The decoder -/

/-- What a run invariant needs of a decoded instruction: a load or store has width 1, 2 or 4; every
other instruction but MUL is ClassS (MUL is, by `decode_mulOK`). -/
def decOK : Instr → Prop
  | .LOAD _ _ _ _ w => w = 1 ∨ w = 2 ∨ w = 4
  | .STORE _ _ _ w => w = 1 ∨ w = 2 ∨ w = 4
  | .MUL .. => True
  | i => classS i = true

/-- Every decoded instruction is `decOK`. -/
theorem decode_decOK (a : Machine) (w : BitVec 32) : decOK (ext_decode a w) := by
  unfold ext_decode
  simp only []
  repeat' split
  all_goals simp only [decOK]
  all_goals first | trivial | omega | rfl

/-- **Every 32-bit word decodes to a ClassS instruction**: ClassI, M, or a CSR or system instruction
(ILLEGAL among them). -/
theorem decode_classS (a : Machine) (w : BitVec 32) : classS (ext_decode a w) = true := by
  have hd := decode_decOK a w
  have hm := decode_mulOK a w
  generalize ext_decode a w = i at hd hm ⊢
  cases i <;> simp only [decOK, mulOK] at hd hm <;> first | exact hd | rfl | simp [classS, classIM, hm]

/-- A decoded load or store has width 1, 2 or 4. -/
theorem decode_width (a : Machine) (w : BitVec 32) :
    (∀ imm rs1 rd u wd, ext_decode a w = .LOAD imm rs1 rd u wd → wd = 1 ∨ wd = 2 ∨ wd = 4) ∧
    (∀ imm rs2 rs1 wd, ext_decode a w = .STORE imm rs2 rs1 wd → wd = 1 ∨ wd = 2 ∨ wd = 4) := by
  have hd := decode_decOK a w
  constructor
  · intro imm rs1 rd u wd h; rw [h] at hd; exact hd
  · intro imm rs2 rs1 wd h; rw [h] at hd; exact hd

/-- The instructions that write `misa`, `mie` or the next pc other than by a jump: the CSR
instructions and MRET. -/
def sysW : Instr → Bool
  | .CSRReg .. | .CSRImm .. | .MRET => true
  | _ => false

/-- A word whose decoding is a CSR instruction or MRET: SYSTEM with funct3's low bits not 00, or MRET's
word. -/
theorem decode_sysW (a : Machine) (w : BitVec 32) (h : sysW (ext_decode a w) = true) :
    w.extractLsb 6 0 = 0b1110011#7 ∧ ((w.extractLsb 14 12).extractLsb 1 0 ≠ 0#2 ∨ w = 0x30200073#32) := by
  have key : ∀ i, ext_decode a w = i → sysW i = true →
      w.extractLsb 6 0 = 0b1110011#7 ∧ ((w.extractLsb 14 12).extractLsb 1 0 ≠ 0#2 ∨ w = 0x30200073#32) := by
    intro i hi hc
    unfold ext_decode at hi
    dsimp only at hi
    generalize w.extractLsb 6 0 = op at hi ⊢
    split at hi
    all_goals subst hi
    all_goals (repeat' split at hc) <;> simp [sysW] at hc
    all_goals refine ⟨rfl, ?_⟩
    all_goals first | (right; simp_all; done) | (left; simp_all; done)
  exact key _ rfl h


/-! ## No step writes HTIF without `tohost`

HTIF changes only in `htif_store`, which a store reaches only in HTIF's window
(`within_htif_writable`), and there is no window without `tohost`. The chain mirrors
`Fast_Arch_Proof/Frame.lean`'s for the platform. -/

theorem setCsr_htif (m : Machine) (c : LIFTRV.Csr) : (m.setCsr c).htif = m.htif := rfl
theorem wX_bits_htif (m : Machine) (r v) : (wX_bits m r v).htif = m.htif := rfl
theorem set_next_pc_htif (m : Machine) (p) : (set_next_pc m p).htif = m.htif := rfl
theorem tick_pc_htif (m : Machine) : (tick_pc m).htif = m.htif := rfl

theorem clint_store_htif (m : Machine) (p w d) : (clint_store m p w d).2.htif = m.htif := by
  unfold clint_store; dsimp only; repeat' split
  all_goals rfl

theorem mmio_write_htif_none (m : Machine) (p w d) (hb : m.htif.tohost_base = none) :
    (mmio_write m p w d).2.htif = m.htif := by
  unfold mmio_write; split
  · exact clint_store_htif ..
  · split
    · rename_i h; simp [within_htif_writable, hb] at h
    · rfl

theorem checked_mem_write_htif_none (m : Machine) (p w d) (hb : m.htif.tohost_base = none) :
    (checked_mem_write m p w d).2.htif = m.htif := by
  unfold checked_mem_write; split
  · exact mmio_write_htif_none _ _ _ _ hb
  · split <;> rfl

theorem vmem_write_htif_none (m : Machine) (rs : RV32_Arch_Model.regidx) (off : BitVec 32) (width : Nat) (d) (acc)
    (hb : m.htif.tohost_base = none) : (vmem_write m rs off width d acc).2.htif = m.htif := by
  unfold vmem_write; dsimp only; split
  · rfl
  · unfold vmem_write_addr; rw [Fast_Arch_Proof.translateAddr_eq]; dsimp only; unfold mem_write_value
    have hx := checked_mem_write_htif_none m ((ext_data_get_addr m rs off).zeroExtend 34) width d hb
    split <;> rename_i heq <;> rw [heq] at hx <;> exact hx

theorem trap_handler_htif (m : Machine) (p i c pc info) : (trap_handler m p i c pc info).2.htif = m.htif := by
  unfold trap_handler; split <;> rfl
theorem exception_handler_htif (m : Machine) (p c pc) : (exception_handler m p c pc).2.htif = m.htif := by
  unfold exception_handler; split
  · exact trap_handler_htif ..
  · rfl
  · rfl
theorem handle_exception_htif (m : Machine) (v e) : (handle_exception m v e).htif = m.htif := by
  unfold handle_exception; simp only [set_next_pc_htif]; exact exception_handler_htif ..
theorem handle_interrupt_htif (m : Machine) (i p) : (handle_interrupt m i p).htif = m.htif := by
  unfold handle_interrupt; simp only [set_next_pc_htif]; exact trap_handler_htif ..
theorem write_CSR_htif (m : Machine) (c v) : (write_CSR m c v).2.htif = m.htif := by
  unfold write_CSR; split <;> first | rfl | (simp [set_mtvec, set_xepc])
theorem doCSR_htif (m : Machine) (c v rd op w) : (doCSR m c v rd op w).2.htif = m.htif := by
  unfold doCSR; split
  · rfl
  · split <;> simp [write_CSR_htif, wX_bits_htif]
theorem jump_to_htif (m : Machine) (t) : (jump_to m t).2.htif = m.htif := by
  unfold jump_to; split <;> rfl

theorem execute_htif_base (m : Machine) (i : Instr) (hc : isC i = false) (hb : m.htif.tohost_base = none) :
    (execute m i).2.htif = m.htif := by
  cases i with
  | STORE imm rs2 rs1 width =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_htif_none m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write hb
    split <;> rename_i heq <;> rw [heq] at this <;> exact this
  | JAL imm rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL; dsimp only
    have := jump_to_htif m (m.pc + imm.signExtend 32)
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_htif]
  | JALR imm rs1 rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR; dsimp only
    have := jump_to_htif m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1)
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_htif]
  | BTYPE imm rs2 rs1 op =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE; dsimp only
    split <;> split
    all_goals first | rfl | exact jump_to_htif _ _
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_LOAD; dsimp only
    split <;> rfl
  | MRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_MRET; dsimp only
    split
    · rfl
    · simp only [set_next_pc_htif]; rw [exception_handler_htif]
  | SRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_SRET; dsimp only
    repeat' split
    all_goals first | rfl | exact exception_handler_htif _ _ _ _
  | WFI => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_WFI; dsimp only; split <;> (try split) <;> rfl
  | CSRReg csr rs1 rd op => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRReg; rw [doCSR_htif]
  | CSRImm csr imm rd op => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRImm; rw [doCSR_htif]
  | _ => first | (cases hc; done) | (simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; rfl)

theorem execute_htif_none (m : Machine) (i : Instr) (hb : m.htif.tohost_base = none) :
    (execute m i).2.htif = m.htif := by
  rw [execute_expandC]
  exact execute_htif_base m (expandC i) (Fast_Arch_Proof.isC_expandC i) hb

theorem run_hart_active_htif_none (a : Machine) (hb : a.htif.tohost_base = none) :
    (run_hart_active a).2.htif = a.htif := by
  unfold run_hart_active
  dsimp only
  split
  · rfl
  · split
    · rfl
    · split
      · split
        · rfl
        · exact execute_htif_none _ _ hb
      · rfl
    · exact execute_htif_none _ _ hb

/-- **Without `tohost`, no step of `try_step` writes HTIF.** -/
theorem try_step_htif_none (a a' : Machine) (w : Bool) (hb : a.htif.tohost_base = none)
    (h : try_step a = .stepped w a') : a'.htif = a.htif := by
  unfold try_step at h
  dsimp only at h
  have hp := run_hart_active_htif_none { a with minstret_increment := should_inc_minstret a a.priv } hb
  rcases hr : run_hart_active { a with minstret_increment := should_inc_minstret a a.priv } with ⟨sv, m1⟩
  rw [hr] at h hp
  dsimp only at h hp
  cases sv with
  | Step_Unsupported_C hh => simp at h
  | Step_Pending_Interrupt i p =>
    simp only [TryStep.stepped.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    split <;> simp [handle_interrupt_htif, hp, tick_pc_htif, setCsr_htif, set_next_pc_htif]
  | Step_Fetch_Failure v e =>
    simp only [TryStep.stepped.injEq] at h
    obtain ⟨rfl, rfl⟩ := h
    split <;> simp [handle_exception_htif, hp, tick_pc_htif, setCsr_htif, set_next_pc_htif]
  | Step_Execute r ib =>
    cases r with
    | Trap p c pc =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [exception_handler_htif, hp, tick_pc_htif, set_next_pc_htif, setCsr_htif]
    | Memory_Exception v e =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [handle_exception_htif, hp, tick_pc_htif, setCsr_htif, set_next_pc_htif]
    | Illegal_Instruction =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [handle_exception_htif, hp, tick_pc_htif, setCsr_htif, set_next_pc_htif]
    | _ =>
      simp only [TryStep.stepped.injEq] at h
      obtain ⟨rfl, rfl⟩ := h
      split <;> simp [hp, tick_pc_htif, setCsr_htif, set_next_pc_htif]

/-! ## `misa`, `mie` and the next pc through one instruction

Only the CSR instructions write `misa` and `mie`. Only the jumps, the taken branches and MRET write the
next pc, and with C off a jump that retires goes to a multiple of 4 (`jump_to` traps on bit 1). -/

/-- A register write keeps the CSRs. -/
theorem wX_bits_csr (m : Machine) (r v) : (wX_bits m r v).csr = m.csr := by
  unfold wX_bits; exact writeX_csr _ _ _

/-- What a store, a trap entry or MRET's return keeps: `misa`, `mie` and the next pc. -/
structure Keep (m m' : Machine) : Prop where
  misa : m'.csr.misa = m.csr.misa
  mie : m'.csr.mie = m.csr.mie
  nextPC : m'.nextPC = m.nextPC

theorem clint_store_keep (m : Machine) (p w d) : Keep m (clint_store m p w d).2 := by
  unfold clint_store; dsimp only; repeat' split
  all_goals exact ⟨rfl, rfl, rfl⟩

theorem htif_store_keep (m : Machine) (p w d) : Keep m (htif_store m p w d).2 := by
  unfold htif_store; dsimp only; repeat' split
  all_goals exact ⟨rfl, rfl, rfl⟩

theorem mmio_write_keep (m : Machine) (p w d) : Keep m (mmio_write m p w d).2 := by
  unfold mmio_write; split
  · exact clint_store_keep ..
  · split
    · exact htif_store_keep ..
    · exact ⟨rfl, rfl, rfl⟩

theorem checked_mem_write_keep (m : Machine) (p w d) : Keep m (checked_mem_write m p w d).2 := by
  unfold checked_mem_write; split
  · exact mmio_write_keep ..
  · split <;> exact ⟨rfl, rfl, rfl⟩

theorem vmem_write_keep (m : Machine) (rs : RV32_Arch_Model.regidx) (off : BitVec 32) (width : Nat) (d) (acc) :
    Keep m (vmem_write m rs off width d acc).2 := by
  unfold vmem_write; dsimp only; split
  · exact ⟨rfl, rfl, rfl⟩
  · unfold vmem_write_addr; rw [Fast_Arch_Proof.translateAddr_eq]; dsimp only; unfold mem_write_value
    have hx := checked_mem_write_keep m ((ext_data_get_addr m rs off).zeroExtend 34) width d
    split <;> rename_i heq <;> rw [heq] at hx <;> exact hx

theorem trap_handler_keep (m : Machine) (p i c pc info) : Keep m (trap_handler m p i c pc info).2 := by
  unfold trap_handler; split <;> exact ⟨rfl, rfl, rfl⟩

theorem exception_handler_keep (m : Machine) (p c pc) : Keep m (exception_handler m p c pc).2 := by
  unfold exception_handler; split
  · exact trap_handler_keep ..
  · exact ⟨rfl, rfl, rfl⟩
  · exact ⟨rfl, rfl, rfl⟩

/-- A jump keeps the CSRs. -/
theorem jump_to_csr (m : Machine) (t) : (jump_to m t).2.csr = m.csr := by
  unfold jump_to; split <;> rfl

/-- **An instruction other than a CSR instruction and MRET keeps `misa` and `mie`.** -/
theorem execute_csr_base (m : Machine) (i : Instr) (hc : isC i = false) (hs : sysW i = false) :
    (execute m i).2.csr.misa = m.csr.misa ∧ (execute m i).2.csr.mie = m.csr.mie := by
  cases i with
  | STORE imm rs2 rs1 width =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_keep m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write
    split <;> rename_i heq <;> rw [heq] at this <;> exact ⟨this.misa, this.mie⟩
  | JAL imm rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL; dsimp only
    have := jump_to_csr m (m.pc + imm.signExtend 32)
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_csr]
  | JALR imm rs1 rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR; dsimp only
    have := jump_to_csr m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1)
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_csr]
  | BTYPE imm rs2 rs1 op =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE; dsimp only
    split <;> split
    all_goals first | exact ⟨rfl, rfl⟩ | (rw [jump_to_csr]; exact ⟨rfl, rfl⟩)
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_LOAD; dsimp only
    split <;> simp [wX_bits_csr]
  | MRET => simp [sysW] at hs
  | CSRReg => simp [sysW] at hs
  | CSRImm => simp [sysW] at hs
  | SRET =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_SRET; dsimp only
    repeat' split
    all_goals first | exact ⟨rfl, rfl⟩ |
      exact ⟨(exception_handler_keep _ _ _ _).misa, (exception_handler_keep _ _ _ _).mie⟩
  | WFI => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_WFI; dsimp only; split <;> (try split) <;> exact ⟨rfl, rfl⟩
  | UTYPE imm rd op => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_UTYPE, wX_bits_csr]
  | ITYPE imm rs1 rd op => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_ITYPE, wX_bits_csr]
  | SHIFTIOP sh rs1 rd op => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_SHIFTIOP, wX_bits_csr]
  | RTYPE rs2 rs1 rd op => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_RTYPE, wX_bits_csr]
  | MUL rs2 rs1 rd op => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_MUL, wX_bits_csr]
  | DIV rs2 rs1 rd u => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_DIV, wX_bits_csr]
  | REM rs2 rs1 rd u => simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_REM, wX_bits_csr]
  | _ => first | (cases hc; done) | (simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; exact ⟨rfl, rfl⟩)

/-- A jump that retires with C off goes to a multiple of 4, when its target is even. -/
theorem jump_to_nextPC4 (m : Machine) (t : BitVec 32) (hz : currentlyEnabled m .Ext_Zca = false)
    (ht : t[0] = false) (hj : (jump_to m t).1 = .Retire_Success) : (jump_to m t).2.nextPC.toNat % 4 = 0 := by
  unfold jump_to at hj ⊢
  by_cases hcnd : (access t 1 == 1#1 && !currentlyEnabled m .Ext_Zca) = true
  · rw [ite_pos' hcnd] at hj; cases hj
  · rw [ite_neg' hcnd]
    apply mod4_of_bits ht
    simp [hz, access] at hcnd
    cases h1 : t[1] <;> simp_all

/-- **An instruction other than a CSR instruction and MRET that retires with C off leaves the next pc a
multiple of 4**, when it was one, the pc is even and the jump and branch offsets are even. -/
theorem execute_nextPC_base (m : Machine) (i : Instr) (hc : isC i = false) (hs : sysW i = false)
    (hz : currentlyEnabled m .Ext_Zca = false) (h0 : m.pc[0] = false) (hn : m.nextPC.toNat % 4 = 0)
    (ho : offsetEven i) (hr : (execute m i).1 = .Retire_Success) : (execute m i).2.nextPC.toNat % 4 = 0 := by
  cases i with
  | JAL imm rd =>
    simp only [offsetEven] at ho
    have ht : (m.pc + imm.signExtend 32)[0] = false := by
      apply add_bit0 _ _ h0; simp [BitVec.getElem_signExtend, ho]
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_JAL at hr ⊢; dsimp only at hr ⊢
    have := jump_to_nextPC4 m _ hz ht
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all <;> exact this
  | JALR imm rs1 rd =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_JALR at hr ⊢; dsimp only at hr ⊢
    have := jump_to_nextPC4 m _ hz (update0_bit0 (rX_bits m rs1 + imm.signExtend 32))
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all <;> exact this
  | BTYPE imm rs2 rs1 op =>
    simp only [offsetEven] at ho
    have ht : (m.pc + imm.signExtend 32)[0] = false := by
      apply add_bit0 _ _ h0; simp [BitVec.getElem_signExtend, ho]
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_BTYPE at hr ⊢
    cases op <;> dsimp only at hr ⊢ <;> split <;> rename_i htk <;>
      first | exact hn | (rw [ite_pos' htk] at hr; exact jump_to_nextPC4 m _ hz ht hr)
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_LOAD at hr ⊢; dsimp only at hr ⊢
    split <;> exact hn
  | STORE imm rs2 rs1 width =>
    simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_keep m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write
    split <;> rename_i heq <;> rw [heq] at this <;> rw [this.nextPC] <;> exact hn
  | MRET => simp [sysW] at hs
  | CSRReg => simp [sysW] at hs
  | CSRImm => simp [sysW] at hs
  | SRET =>
    simp [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_SRET, currentlyEnabled, hartSupports] at hr
    split at hr <;> simp at hr
  | WFI => simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand, execute_hand, execute_WFI] at hr; split at hr <;> (try split at hr) <;> simp at hr
  | _ => first | (cases hc; done) | (simp only [LIFTRV32Sail.RV32_Arch_Model.execute_eq_hand] at *; exact hn)

/-! ## The step of a 32-bit instruction -/

/-- A decoded 32-bit word is not a compressed instruction. -/
theorem isC_decode (m : Machine) (w : BitVec 32) : isC (ext_decode m w) = false := by
  rw [← Fast_Arch_Proof.expandC_ext_decode m w]; exact Fast_Arch_Proof.isC_expandC _

/-- The driver's step after a step that does not wait: `tick_clock` every 2 steps. -/
theorem driverStep_of_try {a m : Machine} (h : try_step a = .stepped false m) (i : Nat) :
    driverStep a i = some (if i + 1 = 2 then (tick_clock m, 0) else (m, i + 1)) := by
  simp only [driverStep, h, plat_insns_per_tick]
  by_cases hi : i = 1 <;> simp_all

/-- `RV32_Arch_Model`'s `run_hart_active` on a 32-bit instruction fetched from RAM, no interrupt pending. -/
theorem arch_run_hart_active_base {a : Machine} (hint : dispatchInterrupt a a.priv = none) (hf : FetchOK a)
    (h0 : a.pc[0] = false) :
    run_hart_active (withInc a) =
      (.Step_Execute (execute (preExec a) (instrAt a)).1 (fetchWord a), (execute (preExec a) (instrAt a)).2) := by
  have hint' : dispatchInterrupt (withInc a) (withInc a).priv = none := hint
  have hf' : fetch (withInc a) = .F_Base (fetchWord a) := arch_fetch (hf.congr rfl rfl rfl rfl) h0
  unfold run_hart_active
  simp only [withInc] at hint' hf'
  simp only [hint', hf']
  rfl

/-- `RV32_Arch_Model`'s step on a 32-bit instruction that retires (no interrupt, a fetch from RAM). -/
theorem arch_try_step_retire {a : Machine} (hint : dispatchInterrupt a a.priv = none) (hf : FetchOK a)
    (h0 : a.pc[0] = false) (hret : (execute (preExec a) (instrAt a)).1 = .Retire_Success) :
    try_step a = .stepped false (stepResult a) := by
  have hrun := arch_run_hart_active_base hint hf h0
  rcases hX : execute (preExec a) (instrAt a) with ⟨r, m⟩
  rw [hX] at hret hrun
  simp only at hret
  subst hret
  unfold try_step stepResult
  simp only [withInc] at hrun
  simp only [hrun]
  erw [hX]
  rfl

/-- `tick_clock` keeps `misa`, `mie` and the pc. -/
theorem tick_clock_keep (m : Machine) :
    (tick_clock m).csr.misa = m.csr.misa ∧ (tick_clock m).csr.mie = m.csr.mie ∧ (tick_clock m).pc = m.pc := by
  unfold tick_clock clint_dispatch; split <;> exact ⟨rfl, rfl, rfl⟩

end LIFTRV32Sail.Sail_Bridge
