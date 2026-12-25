/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the execute lemma for ClassI

ClassI is the base integer class of milestone M2: LUI, AUIPC, JAL, JALR, the six branches, the
loads and stores (bytes, halves, words), the immediate and register operations with the shifts,
and FENCE. `exec_classI` collects the instruction lemmas (`ExecAlu`, `ExecCtl`, `ExecMem`) into
one statement: under `Rel` and the instruction's side condition (`ExecSide`), Sail's `execute`
on `Instr.toSail i` returns `RV32_Arch_Model`'s result and a state that holds `RV32_Arch_Model`'s new machine.

The side conditions:
- JAL and the branches: the target is even. Sail's `jump_to` asserts it; a decoded offset is even
  and the pc is even (`Inv.pc0`), so `step_eq` discharges it (`jal_target_even`).
- loads and stores: `MemOK` (a width of 1, 2 or 4 bytes, aligned, in RAM, not a device).
A misaligned jump target (bit 1 set while C is off) traps in both models; `exec_classI` covers it
too, and the step lemma excludes it (no trap).
-/
import LIFTRV32Sail.Sail_Bridge.ExecMem

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

/-- ClassI: the base integer instructions the bridge proves. -/
def classI : RV32_Arch_Model.Instr → Bool
  | .UTYPE .. | .JAL .. | .JALR .. | .BTYPE .. | .ITYPE .. | .SHIFTIOP .. | .RTYPE .. | .LOAD .. | .STORE ..
  | .FENCE .. => true
  | _ => false

/-- The side condition of one ClassI instruction on the machine it executes on. -/
def ExecSide (a : RV32_Arch_Model.Machine) : RV32_Arch_Model.Instr → Prop
  | .JAL imm _ => (a.pc + imm.signExtend 32)[0] = false
  | .BTYPE imm _ _ _ => (a.pc + imm.signExtend 32)[0] = false
  | .LOAD imm rs1 _ _ w => MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | .STORE imm _ rs1 w => MemOK a (RV32_Arch_Model.rX_bits a rs1 + imm.signExtend 32) w
  | _ => True

/-- **The execute lemma for ClassI.** -/
theorem exec_classI (h : Rel a s) (i : RV32_Arch_Model.Instr) (hi : classI i = true) (hs : ExecSide a i) : ExecRel a s i := by
  cases i with
  | UTYPE imm rd op => exact exec_UTYPE h imm rd op
  | JAL imm rd => exact exec_JAL h imm rd hs
  | JALR imm rs1 rd => exact exec_JALR h imm rs1 rd
  | BTYPE imm rs2 rs1 op => exact exec_BTYPE h imm rs2 rs1 op hs
  | ITYPE imm rs1 rd op => exact exec_ITYPE h imm rs1 rd op
  | SHIFTIOP sh rs1 rd op => exact exec_SHIFTIOP h sh rs1 rd op
  | RTYPE rs2 rs1 rd op => exact exec_RTYPE h rs2 rs1 rd op
  | LOAD imm rs1 rd u w => exact exec_LOAD h imm rs1 rd u w hs
  | STORE imm rs2 rs1 w => exact exec_STORE h imm rs2 rs1 w hs
  | FENCE pred succ => exact exec_FENCE h pred succ
  | _ => simp [classI] at hi

/-! ## Facts the step lemma needs -/

/-- Bit 0 of a sum of two even words is 0. -/
theorem add_bit0 (x y : BitVec 32) (hx : x[0] = false) (hy : y[0] = false) : (x + y)[0] = false := by
  have hx' : x.toNat % 2 = 0 := by
    have := BitVec.getElem_eq_testBit_toNat x 0 (by omega)
    rw [hx] at this; simp [Nat.testBit] at this; omega
  have hy' : y.toNat % 2 = 0 := by
    have := BitVec.getElem_eq_testBit_toNat y 0 (by omega)
    rw [hy] at this; simp [Nat.testBit] at this; omega
  have := BitVec.getElem_eq_testBit_toNat (x + y) 0 (by omega)
  rw [this]; simp [Nat.testBit, BitVec.toNat_add]; omega

/-- A ClassI instruction that retires leaves `nextPC` even when it was even. -/
theorem exec_nextPC_even (i : RV32_Arch_Model.Instr) (hi : classI i = true) (hs : ExecSide a i)
    (hn : a.nextPC[0] = false) : (RV32_Arch_Model.execute a i).2.nextPC[0] = false := by
  cases i with
  | UTYPE imm rd op => cases op <;> simpa [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_UTYPE, RV32_Arch_Model.wX_bits] using hn
  | JAL imm rd =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JAL, arch_jump_to]
    split <;> simp_all [RV32_Arch_Model.wX_bits, RV32_Arch_Model.set_next_pc, ExecSide]
  | JALR imm rs1 rd =>
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_JALR, arch_jump_to]
    split <;> simp_all [RV32_Arch_Model.wX_bits, RV32_Arch_Model.set_next_pc, update0_bit0]
  | BTYPE imm rs2 rs1 op =>
    simp only [ExecSide] at hs
    cases op <;> simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_BTYPE, arch_jump_to] <;> split <;> (try split) <;>
      simp_all [RV32_Arch_Model.set_next_pc]
  | ITYPE imm rs1 rd op => cases op <;> simpa [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_ITYPE, RV32_Arch_Model.wX_bits] using hn
  | SHIFTIOP sh rs1 rd op => cases op <;> simpa [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_SHIFTIOP, RV32_Arch_Model.wX_bits] using hn
  | RTYPE rs2 rs1 rd op => cases op <;> simpa [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_RTYPE, RV32_Arch_Model.wX_bits] using hn
  | LOAD imm rs1 rd u w =>
    simp only [ExecSide] at hs
    have := arch_vmem_read (a := a) rs1 (imm.signExtend 32) _ rfl w hs.aligned hs.mmio_r hs.phys
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_LOAD, this]
    simpa [RV32_Arch_Model.wX_bits] using hn
  | STORE imm rs2 rs1 w =>
    simp only [ExecSide] at hs
    have := fun d => arch_vmem_write (a := a) rs1 (imm.signExtend 32) _ rfl w d hs.aligned hs.mmio_w hs.phys
    simp only [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_STORE, this]
    exact hn
  | FENCE pred succ => simpa [RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_FENCE] using hn
  | _ => simp [classI] at hi

end LIFTRV32Sail.Sail_Bridge
