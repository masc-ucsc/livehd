/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: pico runs equal Sail's model (milestone M3b)

`Pico_Arch.lean` defines a pico run, `Pico.PicoRun n (Pico.archStart img, 0)`: `Arch_Model`'s run on
the pico platform from a program image, each of its first `n` steps `stepOK` (its word `wordOK`, its
store not to the next word), none but the last trapping. This module proves that Sail's model, started
for the pico platform (`Sail_Oracle.startSeqPico`, `PicoStart.lean`), runs the same `n` steps:

- **the run invariant** `PicoInv a`: the pico platform, `misa` RV32I (C off), `mie` 0, the pc a
  multiple of 4, no HTIF (`tohost_base` none, `done` false). The start has it (`picoInv_start`);
- **every step of such a machine is in the class** `StepSICCOff` (`PicoInv.step`): no interrupt is
  pending (`mie` 0); a 32-bit word is fetched from RAM and decodes to a ClassS instruction
  (`decode_classS`), its load or store in RAM when aligned and misaligned otherwise (RAM is the
  whole 32-bit space and no device is below 2^32), so it is a ClassS step; a compressed parcel is a
  C-off step (`ClassCOff.lean`). HTIF has not signalled the end after it (`PicoInv.done_next`: without
  `tohost` no step writes HTIF, `try_step_htif_none`);
- **a step that does not trap keeps the invariant** (`PicoInv.next`): its word is `wordOK`, so it is
  no CSR instruction and not MRET (`wordOK_sysW`), which keeps `misa` and `mie`
  (`execute_csr_base`); it retires, so with C off its next pc is a multiple of 4
  (`execute_nextPC_base`); no step changes the platform (`Fast_Arch_Proof.driverStep_plat`);
- **the run** (`picoRun_classRun`): a pico run is a `ClassSICCOffRun`; and the composed theorem
  `pico_arch_eq_sail`: Sail's start sequence for the pico platform and `n` iterations of its loop end
  in a state related by `Rel` to `Arch_Model`'s machine after `n` driver steps, with the same tick count
  (and Sail's own `loop` passes through it); `pico_arch_eq_sail_le` for every prefix.

The invariant is about `Arch_Model` alone. It does not need `Inv` (the bridge's run theorem gets `Inv`
from `Rel`) and it does not fix the privilege: with `mie` 0 no interrupt is taken in any privilege.

Built by lake only: it imports the Sail model.
-/
import LIFTRVSail.Sail_Bridge.ClassCOff
import LIFTRVSail.Sail_Bridge.PicoStart

set_option linter.unusedSimpArgs false

namespace LIFTRVSail.Sail_Bridge

open LIFTRVSail.Arch_Model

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

/-- What the pico class needs of a decoded instruction: a load or store has width 1, 2 or 4; every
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

/-! ## The run invariant -/

/-- **What every machine of a pico run has before each of its steps**: the pico platform, `misa` RV32I
(C off), `mie` 0 (no interrupt is taken), the pc a multiple of 4, and no HTIF (`tohost_base` none, `done`
false). Only the last step may trap, and nothing is needed after it. -/
structure PicoInv (a : Machine) : Prop where
  plat : a.plat = Platform.pico
  misa : a.csr.misa = Pico.misaPico
  mie : a.csr.mie = 0#32
  pc4 : a.pc.toNat % 4 = 0
  tohost : a.htif.tohost_base = none
  done : a.htif.done = false

/-- With `mie` 0 no interrupt is pending, in any privilege. -/
theorem PicoInv.intr {a : Machine} (hi : PicoInv a) (p : LIFTRV.Priv) : dispatchInterrupt a p = none := by
  simp [dispatchInterrupt, getPendingSet, hi.mie]

/-- `misaPico` has C clear, so Zca is off. -/
theorem PicoInv.zca {a : Machine} (hi : PicoInv a) : currentlyEnabled a .Ext_Zca = false := by
  simp only [currentlyEnabled, hi.misa]
  decide

/-- The pc's bits 0 and 1 are clear. -/
theorem PicoInv.pc0 {a : Machine} (hi : PicoInv a) : a.pc[0] = false := (bits_of_mod4 hi.pc4).1
theorem PicoInv.pc1 {a : Machine} (hi : PicoInv a) : a.pc[1] = false := (bits_of_mod4 hi.pc4).2

/-- On the pico platform without HTIF, no 32-bit address is a device's. -/
theorem PicoInv.mmio_r {a : Machine} (hi : PicoInv a) (x : BitVec 32) (w : Nat) (hw : w ≤ 4) :
    within_mmio_readable a (x.zeroExtend 34) w = false := by
  have hx : (x.zeroExtend 34).toNat < 2 ^ 32 := by simp; omega
  simp only [within_mmio_readable, within_clint, within_htif_readable, within_htif_writable, hi.plat, hi.tohost]
  simp only [Platform.pico]
  simp
  omega

/-- The same for writes. -/
theorem PicoInv.mmio_w {a : Machine} (hi : PicoInv a) (x : BitVec 32) (w : Nat) (hw : w ≤ 4) :
    within_mmio_writable a (x.zeroExtend 34) w = false := by
  have hx : (x.zeroExtend 34).toNat < 2 ^ 32 := by simp; omega
  simp only [within_mmio_writable, within_clint, within_htif_writable, hi.plat, hi.tohost]
  simp only [Platform.pico]
  simp
  omega

/-- On the pico platform every address below 2^32 is RAM. -/
theorem PicoInv.ram {a : Machine} (hi : PicoInv a) (k : Nat) (hk : k < 2 ^ 32) : inRAM a.plat k := by
  rw [hi.plat]
  simp only [inRAM, Platform.pico]
  simp
  omega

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

theorem vmem_write_htif_none (m : Machine) (rs : Arch_Model.regidx) (off : BitVec 32) (width : Nat) (d) (acc)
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
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_htif_none m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write hb
    split <;> rename_i heq <;> rw [heq] at this <;> exact this
  | JAL imm rd =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL; dsimp only
    have := jump_to_htif m (m.pc + imm.signExtend 32)
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_htif]
  | JALR imm rs1 rd =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR; dsimp only
    have := jump_to_htif m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1)
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_htif]
  | BTYPE imm rs2 rs1 op =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE; dsimp only
    split <;> split
    all_goals first | rfl | exact jump_to_htif _ _
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_LOAD; dsimp only
    split <;> rfl
  | MRET =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_MRET; dsimp only
    split
    · rfl
    · simp only [set_next_pc_htif]; rw [exception_handler_htif]
  | SRET =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_SRET; dsimp only
    repeat' split
    all_goals first | rfl | exact exception_handler_htif _ _ _ _
  | WFI => simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_WFI; dsimp only; split <;> (try split) <;> rfl
  | CSRReg csr rs1 rd op => simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRReg; rw [doCSR_htif]
  | CSRImm csr imm rd op => simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_CSRImm; rw [doCSR_htif]
  | _ => first | (cases hc; done) | (simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; rfl)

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

theorem vmem_write_keep (m : Machine) (rs : Arch_Model.regidx) (off : BitVec 32) (width : Nat) (d) (acc) :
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
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_keep m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write
    split <;> rename_i heq <;> rw [heq] at this <;> exact ⟨this.misa, this.mie⟩
  | JAL imm rd =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_JAL; dsimp only
    have := jump_to_csr m (m.pc + imm.signExtend 32)
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_csr]
  | JALR imm rs1 rd =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_JALR; dsimp only
    have := jump_to_csr m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1)
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all [wX_bits_csr]
  | BTYPE imm rs2 rs1 op =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_BTYPE; dsimp only
    split <;> split
    all_goals first | exact ⟨rfl, rfl⟩ | (rw [jump_to_csr]; exact ⟨rfl, rfl⟩)
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_LOAD; dsimp only
    split <;> simp [wX_bits_csr]
  | MRET => simp [sysW] at hs
  | CSRReg => simp [sysW] at hs
  | CSRImm => simp [sysW] at hs
  | SRET =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_SRET; dsimp only
    repeat' split
    all_goals first | exact ⟨rfl, rfl⟩ |
      exact ⟨(exception_handler_keep _ _ _ _).misa, (exception_handler_keep _ _ _ _).mie⟩
  | WFI => simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_WFI; dsimp only; split <;> (try split) <;> exact ⟨rfl, rfl⟩
  | UTYPE imm rd op => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_UTYPE, wX_bits_csr]
  | ITYPE imm rs1 rd op => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_ITYPE, wX_bits_csr]
  | SHIFTIOP sh rs1 rd op => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_SHIFTIOP, wX_bits_csr]
  | RTYPE rs2 rs1 rd op => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_RTYPE, wX_bits_csr]
  | MUL rs2 rs1 rd op => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_MUL, wX_bits_csr]
  | DIV rs2 rs1 rd u => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_DIV, wX_bits_csr]
  | REM rs2 rs1 rd u => simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_REM, wX_bits_csr]
  | _ => first | (cases hc; done) | (simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; exact ⟨rfl, rfl⟩)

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
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_JAL at hr ⊢; dsimp only at hr ⊢
    have := jump_to_nextPC4 m _ hz ht
    rcases hj : jump_to m (m.pc + imm.signExtend 32) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all <;> exact this
  | JALR imm rs1 rd =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_JALR at hr ⊢; dsimp only at hr ⊢
    have := jump_to_nextPC4 m _ hz (update0_bit0 (rX_bits m rs1 + imm.signExtend 32))
    rcases hj : jump_to m (updateSubrange (rX_bits m rs1 + imm.signExtend 32) 0 0 0#1) with ⟨r, m'⟩
    rw [hj] at this
    cases r <;> simp_all <;> exact this
  | BTYPE imm rs2 rs1 op =>
    simp only [offsetEven] at ho
    have ht : (m.pc + imm.signExtend 32)[0] = false := by
      apply add_bit0 _ _ h0; simp [BitVec.getElem_signExtend, ho]
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_BTYPE at hr ⊢
    cases op <;> dsimp only at hr ⊢ <;> split <;> rename_i htk <;>
      first | exact hn | (rw [ite_pos' htk] at hr; exact jump_to_nextPC4 m _ hz ht hr)
  | LOAD imm rs1 rd u w =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand] at hr ⊢; unfold execute_hand execute_LOAD at hr ⊢; dsimp only at hr ⊢
    split <;> exact hn
  | STORE imm rs2 rs1 width =>
    simp only [LIFTRVSail.Arch_Model.execute_eq_hand]; unfold execute_hand execute_STORE; dsimp only
    have := vmem_write_keep m rs1 (imm.signExtend 32) width
      (((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)) .Write
    split <;> rename_i heq <;> rw [heq] at this <;> rw [this.nextPC] <;> exact hn
  | MRET => simp [sysW] at hs
  | CSRReg => simp [sysW] at hs
  | CSRImm => simp [sysW] at hs
  | SRET =>
    simp [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_SRET, currentlyEnabled, hartSupports] at hr
    split at hr <;> simp at hr
  | WFI => simp only [LIFTRVSail.Arch_Model.execute_eq_hand, execute_hand, execute_WFI] at hr; split at hr <;> (try split at hr) <;> simp at hr
  | _ => first | (cases hc; done) | (simp only [LIFTRVSail.Arch_Model.execute_eq_hand] at *; exact hn)

/-! ## The pico step -/

/-- A decoded 32-bit word is not a compressed instruction. -/
theorem isC_decode (m : Machine) (w : BitVec 32) : isC (ext_decode m w) = false := by
  rw [← Fast_Arch_Proof.expandC_ext_decode m w]; exact Fast_Arch_Proof.isC_expandC _

/-- At a pc that is a multiple of 4, the fetched word is the pico profile's word at the pc. -/
theorem fetchWord_rd32 {a : Machine} (h4 : a.pc.toNat % 4 = 0) : fetchWord a = Pico.rd32 a.mem a.pc := by
  have h2 : (a.pc + 2#32).toNat = a.pc.toNat + 2 := by
    have := a.pc.isLt; rw [BitVec.toNat_add]; simp; omega
  rw [fetchWord, h2, Fast_Arch_Proof.readBytes_two, Fast_Arch_Proof.readBytes_two, Pico.rd32,
    show a.pc.toNat + 2 + 1 = a.pc.toNat + 3 by omega]
  conv => rhs; rw [BitVec.append_assoc]
  rfl

/-- **A `wordOK` word decodes to no CSR instruction and not MRET.** -/
theorem wordOK_sysW (m : Machine) (w : BitVec 32) (hw : Pico.wordOK w = true) : sysW (ext_decode m w) = false := by
  cases h : sysW (ext_decode m w)
  · rfl
  · obtain ⟨hop, hf⟩ := decode_sysW m w h
    simp only [Pico.wordOK, hop, ite_true] at hw
    rcases hf with hf | hf <;> simp_all

/-! ## Every step of a pico machine is in the class -/

/-- A 32-bit word is fetched from RAM, outside the devices. -/
theorem PicoInv.fetchOK {a : Machine} (hi : PicoInv a) (hr : isRVC (fetchHalf a) = false) : FetchOK a where
  align := by simp [access, hi.pc1]
  ram := fun k hk => hi.ram _ (by have := a.pc.isLt; have := hi.pc4; omega)
  mmio_lo := hi.mmio_r _ 2 (by omega)
  mmio_hi := hi.mmio_r _ 2 (by omega)
  word := hr

/-- A compressed parcel is fetched from RAM, outside the devices. -/
theorem PicoInv.fetchOKC {a : Machine} (hi : PicoInv a) (hr : isRVC (fetchHalf a) = true) : FetchOKC a where
  ram := fun k hk => hi.ram _ (by have := a.pc.isLt; have := hi.pc4; omega)
  mmio_lo := hi.mmio_r _ 2 (by omega)
  word := hr

/-- On the pico platform, a load or store of 1, 2 or 4 bytes is in RAM when aligned, and misaligned
otherwise. -/
theorem PicoInv.access {a : Machine} (hi : PicoInv a) (v : BitVec 32) (wd : Nat) (hwd : wd = 1 ∨ wd = 2 ∨ wd = 4) :
    MemOK a v wd ∨ DevOK a v wd ∨ MisOK v wd ∨ FaultOK a v wd := by
  by_cases hal : v.toNat % wd = 0
  · left
    exact ⟨hwd, hal, fun k hk => hi.ram _ (by have := v.isLt; rcases hwd with rfl | rfl | rfl <;> omega),
      hi.mmio_r v wd (by omega), hi.mmio_w v wd (by omega)⟩
  · exact Or.inr (Or.inr (Or.inl ⟨hwd, hal⟩))

/-- The load or store of the instruction at the pc is in RAM or misaligned. -/
theorem PicoInv.memSideT {a : Machine} (hi : PicoInv a) : MemSideT a (instrAt a) := by
  have hw := decode_width a (fetchWord a)
  generalize hI : instrAt a = i
  cases i with
  | LOAD imm rs1 rd u wd => exact hi.access _ wd (hw.1 imm rs1 rd u wd hI)
  | STORE imm rs2 rs1 wd => exact hi.access _ wd (hw.2 imm rs2 rs1 wd hI)
  | _ => trivial

/-- **Every step of a machine with the pico invariant is in the class** (ClassSIC or a compressed parcel
with C off): no interrupt, a fetch from RAM, every decoded instruction ClassS, every load or store in RAM
or misaligned. -/
theorem PicoInv.step {a : Machine} (hi : PicoInv a) : StepSICCOff a := by
  cases hr : isRVC (fetchHalf a)
  · exact Or.inl (Or.inl (Or.inl ⟨hi.intr _, hi.fetchOK hr, decode_classS _ _, hi.memSideT⟩))
  · exact Or.inr ⟨hi.intr _, hi.fetchOKC hr, hi.zca, hi.pc1⟩

/-- **After any step of a machine with the pico invariant, HTIF has not signalled the end.** -/
theorem PicoInv.done_next {a : Machine} (hi : PicoInv a) : (stepNext a).htif.done = false := by
  unfold stepNext
  split
  · rename_i w m h; rw [try_step_htif_none a m w hi.tohost h]; exact hi.done
  · exact hi.done

/-! ## The invariant across a step that does not trap -/

/-- The driver's step after a step that does not wait: `tick_clock` every 2 steps. -/
theorem driverStep_of_try {a m : Machine} (h : try_step a = .stepped false m) (i : Nat) :
    driverStep a i = some (if i + 1 = 2 then (tick_clock m, 0) else (m, i + 1)) := by
  simp only [driverStep, h, plat_insns_per_tick]
  by_cases hi : i = 1 <;> simp_all

/-- `Arch_Model`'s `run_hart_active` on a 32-bit instruction fetched from RAM, no interrupt pending. -/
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

/-- `Arch_Model`'s step on a 32-bit instruction that retires (no interrupt, a fetch from RAM). -/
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

/-- A 32-bit step that does not trap (`Pico.archTraps` false) retires. -/
theorem retire_of_archTraps {a : Machine} (hint : dispatchInterrupt a a.priv = none) (hf : FetchOK a)
    (h0 : a.pc[0] = false) (ht : Pico.archTraps a = false) :
    (execute (preExec a) (instrAt a)).1 = .Retire_Success := by
  have hrun := arch_run_hart_active_base hint hf h0
  unfold Pico.archTraps at ht
  simp only [withInc] at hrun
  rw [hrun] at ht
  revert ht
  cases (execute (preExec a) (instrAt a)).1 <;> simp

/-- A compressed parcel with C off traps (it is illegal). -/
theorem archTraps_cOff {a : Machine} (hs : StepCOff a) (h0 : a.pc[0] = false) : Pico.archTraps a = true := by
  have hint : dispatchInterrupt (withInc a) (withInc a).priv = none := hs.intr
  have hf : fetch (withInc a) = .F_RVC (fetchHalf a) := arch_fetchCOff (hs.fetch.congr rfl rfl rfl) h0 hs.pc1
  have hz : currentlyEnabled (withInc a) .Ext_Zca = false := hs.zca
  unfold Pico.archTraps run_hart_active
  simp only [withInc] at hint hf hz
  simp only [hint, hf, hz, Bool.false_eq_true, ite_false]

/-- `tick_clock` keeps `misa`, `mie` and the pc. -/
theorem tick_clock_keep (m : Machine) :
    (tick_clock m).csr.misa = m.csr.misa ∧ (tick_clock m).csr.mie = m.csr.mie ∧ (tick_clock m).pc = m.pc := by
  unfold tick_clock clint_dispatch; split <;> exact ⟨rfl, rfl, rfl⟩

/-- **A step that does not trap keeps the pico invariant**: its word is `wordOK` (no CSR instruction, no
MRET), so `misa` and `mie` stay; it retires, so with C off the next pc is a multiple of 4; no step changes
the platform or, without `tohost`, HTIF. -/
theorem PicoInv.next {a : Machine} (hi : PicoInv a) (hok : Pico.stepOK a = true) (ht : Pico.archTraps a = false)
    (i : Nat) (p : Machine × Nat) (hp : driverStep a i = some p) : PicoInv p.1 := by
  have hpl := Fast_Arch_Proof.driverStep_plat a p.1 i p.2 hp
  cases hr : isRVC (fetchHalf a)
  case true =>
    have := archTraps_cOff ⟨hi.intr _, hi.fetchOKC hr, hi.zca, hi.pc1⟩ hi.pc0
    rw [ht] at this; cases this
  case false =>
  have hf := hi.fetchOK hr
  have hret := retire_of_archTraps (hi.intr _) hf hi.pc0 ht
  have htry := arch_try_step_retire (hi.intr _) hf hi.pc0 hret
  have hd := driverStep_of_try htry i
  rw [hp] at hd
  have hword : Pico.wordOK (Pico.rd32 a.mem a.pc) = true := by
    simp only [Pico.stepOK, Bool.and_eq_true] at hok; exact hok.1
  rw [← fetchWord_rd32 hi.pc4] at hword
  have hsys : sysW (instrAt a) = false := wordOK_sysW a _ hword
  have hc : isC (instrAt a) = false := isC_decode a _
  have hcsr := execute_csr_base (preExec a) (instrAt a) hc hsys
  have hz : currentlyEnabled (preExec a) .Ext_Zca = false := hi.zca
  have hn4 : (preExec a).nextPC.toNat % 4 = 0 := by
    show (a.pc + 4#32).toNat % 4 = 0
    have := a.pc.isLt; have := hi.pc4; rw [BitVec.toNat_add]; simp; omega
  have hnext := execute_nextPC_base (preExec a) (instrAt a) hc hsys hz hi.pc0 hn4 (decode_offsetEven a _) hret
  have hsr : (stepResult a).csr.misa = a.csr.misa ∧ (stepResult a).csr.mie = a.csr.mie ∧
      (stepResult a).pc.toNat % 4 = 0 := by
    unfold stepResult
    dsimp only
    split <;> exact ⟨hcsr.1, hcsr.2, hnext⟩
  have hht : (stepResult a).htif = a.htif := try_step_htif_none a _ false hi.tohost htry
  have hp1 : p.1 = stepResult a ∨ p.1 = tick_clock (stepResult a) := by
    split at hd <;> simp only [Option.some.injEq] at hd <;> subst hd
    · right; rfl
    · left; rfl
  refine ⟨by rw [hpl, hi.plat], ?_, ?_, ?_, ?_, ?_⟩
  all_goals rcases hp1 with h1 | h1 <;> rw [h1]
  all_goals first
    | (rw [hsr.1, hi.misa])
    | (rw [(tick_clock_keep _).1, hsr.1, hi.misa])
    | (rw [hsr.2.1, hi.mie])
    | (rw [(tick_clock_keep _).2.1, hsr.2.1, hi.mie])
    | exact hsr.2.2
    | (rw [(tick_clock_keep _).2.2]; exact hsr.2.2)
    | (rw [hht, hi.tohost])
    | (rw [tick_clock_htif, hht, hi.tohost])
    | (rw [hht, hi.done])
    | (rw [tick_clock_htif, hht, hi.done])

/-! ## The run -/

/-- `Arch_Model`'s start on the pico platform has the pico invariant. -/
theorem picoInv_start (img : HDLProof.Run.Image) : PicoInv (Pico.archStart img) :=
  ⟨rfl, rfl, rfl, rfl, rfl, rfl⟩

/-- **A pico run is a run of the bridge's class**: from a machine with the pico invariant, each of the
first `n` driver steps of a `PicoRun` is a ClassSIC step or a compressed parcel with C off, after which
HTIF has not signalled the end. -/
theorem picoRun_classRun : ∀ (n : Nat) (a : Machine) (i : Nat), PicoInv a → Pico.PicoRun n (a, i) →
    ClassSICCOffRun n (a, i)
  | 0, _, _, _, _ => trivial
  | n + 1, a, i, hi, ⟨hok, hnt, hrest⟩ => by
    refine ⟨⟨hi.step, hi.done_next⟩, fun p hp => ?_⟩
    cases n with
    | zero => trivial
    | succ n' =>
      obtain ⟨b, j⟩ := p
      exact picoRun_classRun (n' + 1) b j (hi.next hok (hnt (by omega)) i (b, j) hp) (hrest _ hp)

/-- **A pico run from the image is a run of the bridge's class.** -/
theorem picoRun_classRun_start (img : HDLProof.Run.Image) (n : Nat) (hrun : Pico.PicoRun n (Pico.archStart img, 0)) :
    ClassSICCOffRun n (Pico.archStart img, 0) :=
  picoRun_classRun n _ 0 (picoInv_start img) hrun

/-- A prefix of a pico run is a pico run. -/
theorem PicoRun.le : ∀ {n j : Nat} {p : Machine × Nat}, j ≤ n → Pico.PicoRun n p → Pico.PicoRun j p
  | _, 0, _, _, _ => trivial
  | 0, _ + 1, _, hj, _ => absurd hj (by omega)
  | n + 1, j + 1, (a, i), hj, ⟨hok, hnt, hrest⟩ =>
    ⟨hok, fun hj0 => hnt (by omega), fun p hp => PicoRun.le (by omega) (hrest p hp)⟩

/-- **Pico runs equal Sail's model.** If `Arch_Model`'s run from the pico start of a program image is a
pico run for `n` steps (`Pico.PicoRun`: each step `stepOK`, none but the last traps), then `n` driver
steps of `Arch_Model` end in a machine `a'` with tick count `k'`, and Sail's start sequence for the pico
platform followed by `n` iterations of its generated loop, from the oracle's start state with the whole
RAM filled from 0, succeeds and ends in a state `s'` related to `a'` by `Rel`, with the same tick count.
Sail's own `loop`, after the start sequence, passes through `s'` and goes on with the rest of its fuel,
when `n ≤ 2 ^ 62`. -/
theorem pico_arch_eq_sail (img : HDLProof.Run.Image) (n : Nat) (hrun : Pico.PicoRun n (Pico.archStart img, 0)) :
    ∃ a' k' s', archRunN n (Pico.archStart img, 0) = some (a', k') ∧
      (Sail_Oracle.startSeqPico >>= fun _ => LeanRV32IMC.Functions.loop.while_0 n (0, 0)) (Sail_Oracle.startStateAt 0 img ramKiBPico) =
        EStateM.Result.ok (k', 0) s' ∧
      Rel a' s' ∧
      (n ≤ 2 ^ 62 →
        (Sail_Oracle.startSeqPico >>= fun _ => LeanRV32IMC.Functions.loop ()) (Sail_Oracle.startStateAt 0 img ramKiBPico) =
          (LeanRV32IMC.Functions.loop.while_0 (2 ^ 62 - n) (k', 0) >>= fun _ => pure ()) s') := by
  obtain ⟨s1, hstart, hrel⟩ := oracle_start_rel_pico img
  obtain ⟨a', k', s', hrunN, hloop, hrel', -, -⟩ :=
    arch_eq_sail_on_classSICCOff n _ 0 0 s1 hrel rfl (picoRun_classRun_start img n hrun)
  refine ⟨a', k', s', hrunN, ?_, hrel', fun hn => ?_⟩
  · rw [bind_of hstart]; exact hloop
  · rw [loop_prefix n hn, bind_of hstart, bind_of hloop]

/-- **Every prefix of a pico run equals Sail's model**: `pico_arch_eq_sail` at each `j ≤ n`. -/
theorem pico_arch_eq_sail_le (img : HDLProof.Run.Image) (n : Nat) (hrun : Pico.PicoRun n (Pico.archStart img, 0))
    (j : Nat) (hj : j ≤ n) :
    ∃ a' k' s', archRunN j (Pico.archStart img, 0) = some (a', k') ∧
      (Sail_Oracle.startSeqPico >>= fun _ => LeanRV32IMC.Functions.loop.while_0 j (0, 0)) (Sail_Oracle.startStateAt 0 img ramKiBPico) =
        EStateM.Result.ok (k', 0) s' ∧
      Rel a' s' ∧
      (j ≤ 2 ^ 62 →
        (Sail_Oracle.startSeqPico >>= fun _ => LeanRV32IMC.Functions.loop ()) (Sail_Oracle.startStateAt 0 img ramKiBPico) =
          (LeanRV32IMC.Functions.loop.while_0 (2 ^ 62 - j) (k', 0) >>= fun _ => pure ()) s') :=
  pico_arch_eq_sail img j (PicoRun.le hj hrun)

end LIFTRVSail.Sail_Bridge
