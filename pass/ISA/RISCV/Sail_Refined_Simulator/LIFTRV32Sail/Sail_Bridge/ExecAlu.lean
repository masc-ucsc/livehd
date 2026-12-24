/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: the integer computational instructions

`ExecRel a s i` for LUI, AUIPC, the immediate operations (ADDI, SLTI, SLTIU, XORI, ORI, ANDI), the
immediate shifts (SLLI, SRLI, SRAI) and the register operations (ADD, SUB, SLL, SLT, SLTU, XOR,
SRL, SRA, OR, AND), for every register index (x0 included) and every machine under `Rel`. None of
them has a side condition: they read registers, write one, and retire.

Each proof unfolds Sail's `execute_*` and `RV32_Arch_Model`'s, rewrites the register reads and the write by
`Rel.rX_bits` and `wX_bits_eq`, and closes by `rfl`: the two compute the same value.
-/
import LIFTRV32Sail.Sail_Bridge.Norm

set_option linter.unusedSimpArgs false

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

variable {a : RV32_Arch_Model.Machine} {s : St}

theorem exec_UTYPE (h : Rel a s) (imm : BitVec 20) (rd : BitVec 5) (op : RV32_Arch_Model.uop) :
    ExecRel a s (.UTYPE imm rd op) := by
  rw [execRel_hand]
  cases op <;>
  · refine ⟨_, ?_, h.wX rd _, Frame.wX s rd _⟩
    simp only [Instr.toSail, uopToSail, execute, execute_UTYPE, RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_UTYPE, wX_bits_eq,
      bind, EStateM.bind, pure, EStateM.pure, resToSail, RV32_Arch_Model.RETIRE_SUCCESS, RETIRE_SUCCESS,
      get_arch_pc, h.readReg .PC a.pc rfl]
    all_goals rfl

theorem exec_ITYPE (h : Rel a s) (imm : BitVec 12) (rs1 rd : BitVec 5) (op : RV32_Arch_Model.iop) :
    ExecRel a s (.ITYPE imm rs1 rd op) := by
  rw [execRel_hand]
  cases op <;>
  · refine ⟨_, ?_, h.wX rd _, Frame.wX s rd _⟩
    simp only [Instr.toSail, iopToSail, execute, execute_ITYPE, RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_ITYPE, h.rX_bits,
      wX_bits_eq, bind, EStateM.bind, pure, EStateM.pure, resToSail, RV32_Arch_Model.RETIRE_SUCCESS, RETIRE_SUCCESS,
      bool_to_bits_eq, zopz0zI_u_eq]
    all_goals rfl

theorem exec_SHIFTIOP (h : Rel a s) (sh : BitVec 6) (rs1 rd : BitVec 5) (op : RV32_Arch_Model.sop) :
    ExecRel a s (.SHIFTIOP sh rs1 rd op) := by
  rw [execRel_hand]
  cases op <;>
  · refine ⟨_, ?_, h.wX rd _, Frame.wX s rd _⟩
    simp only [Instr.toSail, sopToSail, execute, execute_SHIFTIOP, RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_SHIFTIOP,
      h.rX_bits, wX_bits_eq, bind, EStateM.bind, pure, EStateM.pure, resToSail, RV32_Arch_Model.RETIRE_SUCCESS,
      RETIRE_SUCCESS]
    all_goals rfl

theorem exec_RTYPE (h : Rel a s) (rs2 rs1 rd : BitVec 5) (op : RV32_Arch_Model.rop) :
    ExecRel a s (.RTYPE rs2 rs1 rd op) := by
  rw [execRel_hand]
  cases op <;>
  · refine ⟨_, ?_, h.wX rd _, Frame.wX s rd _⟩
    simp only [Instr.toSail, ropToSail, execute, execute_RTYPE, RV32_Arch_Model.execute_eq_hand, RV32_Arch_Model.execute_hand, RV32_Arch_Model.execute_RTYPE, h.rX_bits,
      wX_bits_eq, bind, EStateM.bind, pure, EStateM.pure, resToSail, RV32_Arch_Model.RETIRE_SUCCESS, RETIRE_SUCCESS,
      bool_to_bits_eq, zopz0zI_u_eq]
    all_goals rfl

end LIFTRV32Sail.Sail_Bridge
