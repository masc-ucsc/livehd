/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: `RV32_Arch_Model`'s instructions and results as Sail's

`RV32_Arch_Model`'s types (`RV32_Arch_Model/Types.lean`) are Sail's, restricted to this configuration, with Sail's
constructor names. The maps below are renamings: `Instr.toSail` wraps register indices in Sail's
`regidx`, widens the load and store width to Sail's `Int`, and adds Sail's `Unit` arguments.

The compressed instructions wrap their 3-bit registers in Sail's `cregidx`. `C_UNSUPPORTED` (not a
Sail constructor; no decoder returns it since M4's C slice) maps to Sail's `C_ILLEGAL`.
-/
import LIFTRV32Sail.Sail_Bridge.Rel

namespace LIFTRV32Sail.Sail_Bridge

open PreSail LeanRV32IMC.Functions

def uopToSail : RV32_Arch_Model.uop → uop
  | .LUI => .LUI
  | .AUIPC => .AUIPC

def bopToSail : RV32_Arch_Model.bop → bop
  | .BEQ => .BEQ
  | .BNE => .BNE
  | .BLT => .BLT
  | .BGE => .BGE
  | .BLTU => .BLTU
  | .BGEU => .BGEU

def iopToSail : RV32_Arch_Model.iop → iop
  | .ADDI => .ADDI
  | .SLTI => .SLTI
  | .SLTIU => .SLTIU
  | .XORI => .XORI
  | .ORI => .ORI
  | .ANDI => .ANDI

def sopToSail : RV32_Arch_Model.sop → sop
  | .SLLI => .SLLI
  | .SRLI => .SRLI
  | .SRAI => .SRAI

def ropToSail : RV32_Arch_Model.rop → rop
  | .ADD => .ADD
  | .SUB => .SUB
  | .SLL => .SLL
  | .SLT => .SLT
  | .SLTU => .SLTU
  | .XOR => .XOR
  | .SRL => .SRL
  | .SRA => .SRA
  | .OR => .OR
  | .AND => .AND

def csropToSail : RV32_Arch_Model.csrop → csrop
  | .CSRRW => .CSRRW
  | .CSRRS => .CSRRS
  | .CSRRC => .CSRRC

def mulopToSail (m : RV32_Arch_Model.mul_op) : mul_op :=
  { high := m.high, signed_rs1 := m.signed_rs1, signed_rs2 := m.signed_rs2 }

/-- `RV32_Arch_Model`'s instruction as Sail's. -/
def Instr.toSail : RV32_Arch_Model.Instr → instruction
  | .UTYPE imm rd op => .UTYPE (imm, .Regidx rd, uopToSail op)
  | .JAL imm rd => .JAL (imm, .Regidx rd)
  | .JALR imm rs1 rd => .JALR (imm, .Regidx rs1, .Regidx rd)
  | .BTYPE imm rs2 rs1 op => .BTYPE (imm, .Regidx rs2, .Regidx rs1, bopToSail op)
  | .ITYPE imm rs1 rd op => .ITYPE (imm, .Regidx rs1, .Regidx rd, iopToSail op)
  | .SHIFTIOP shamt rs1 rd op => .SHIFTIOP (shamt, .Regidx rs1, .Regidx rd, sopToSail op)
  | .RTYPE rs2 rs1 rd op => .RTYPE (.Regidx rs2, .Regidx rs1, .Regidx rd, ropToSail op)
  | .LOAD imm rs1 rd u width => .LOAD (imm, .Regidx rs1, .Regidx rd, u, (width : Int))
  | .STORE imm rs2 rs1 width => .STORE (imm, .Regidx rs2, .Regidx rs1, (width : Int))
  | .FENCE pred succ => .FENCE (pred, succ)
  | .FENCE_TSO => .FENCE_TSO ()
  | .ECALL => .ECALL ()
  | .MRET => .MRET ()
  | .SRET => .SRET ()
  | .EBREAK => .EBREAK ()
  | .WFI => .WFI ()
  | .FENCE_RESERVED fm pred succ rs rd => .FENCE_RESERVED (fm, pred, succ, .Regidx rs, .Regidx rd)
  | .FENCEI_RESERVED imm rs rd => .FENCEI_RESERVED (imm, .Regidx rs, .Regidx rd)
  | .MUL rs2 rs1 rd op => .MUL (.Regidx rs2, .Regidx rs1, .Regidx rd, mulopToSail op)
  | .DIV rs2 rs1 rd u => .DIV (.Regidx rs2, .Regidx rs1, .Regidx rd, u)
  | .REM rs2 rs1 rd u => .REM (.Regidx rs2, .Regidx rs1, .Regidx rd, u)
  | .CSRReg csr rs1 rd op => .CSRReg (csr, .Regidx rs1, .Regidx rd, csropToSail op)
  | .CSRImm csr imm rd op => .CSRImm (csr, imm, .Regidx rd, csropToSail op)
  | .FENCEI => .FENCEI ()
  | .ILLEGAL w => .ILLEGAL w
  | .C_ILLEGAL h => .C_ILLEGAL h
  | .C_NOP imm => .C_NOP imm
  | .C_ADDI4SPN rdc nzimm => .C_ADDI4SPN (.Cregidx rdc, nzimm)
  | .C_LW uimm rsc rdc => .C_LW (uimm, .Cregidx rsc, .Cregidx rdc)
  | .C_SW uimm rsc1 rsc2 => .C_SW (uimm, .Cregidx rsc1, .Cregidx rsc2)
  | .C_ADDI imm rsd => .C_ADDI (imm, .Regidx rsd)
  | .C_JAL imm => .C_JAL imm
  | .C_LI imm rd => .C_LI (imm, .Regidx rd)
  | .C_ADDI16SP imm => .C_ADDI16SP imm
  | .C_LUI imm rd => .C_LUI (imm, .Regidx rd)
  | .C_SRLI shamt rsd => .C_SRLI (shamt, .Cregidx rsd)
  | .C_SRAI shamt rsd => .C_SRAI (shamt, .Cregidx rsd)
  | .C_ANDI imm rsd => .C_ANDI (imm, .Cregidx rsd)
  | .C_SUB rsd rs2 => .C_SUB (.Cregidx rsd, .Cregidx rs2)
  | .C_XOR rsd rs2 => .C_XOR (.Cregidx rsd, .Cregidx rs2)
  | .C_OR rsd rs2 => .C_OR (.Cregidx rsd, .Cregidx rs2)
  | .C_AND rsd rs2 => .C_AND (.Cregidx rsd, .Cregidx rs2)
  | .C_J imm => .C_J imm
  | .C_BEQZ imm rs => .C_BEQZ (imm, .Cregidx rs)
  | .C_BNEZ imm rs => .C_BNEZ (imm, .Cregidx rs)
  | .C_SLLI shamt rsd => .C_SLLI (shamt, .Regidx rsd)
  | .C_LWSP uimm rd => .C_LWSP (uimm, .Regidx rd)
  | .C_SWSP uimm rs2 => .C_SWSP (uimm, .Regidx rs2)
  | .C_JR rs1 => .C_JR (.Regidx rs1)
  | .C_JALR rs1 => .C_JALR (.Regidx rs1)
  | .C_MV rd rs2 => .C_MV (.Regidx rd, .Regidx rs2)
  | .C_EBREAK => .C_EBREAK ()
  | .C_ADD rsd rs2 => .C_ADD (.Regidx rsd, .Regidx rs2)
  | .C_UNSUPPORTED h => .C_ILLEGAL h

/-- `RV32_Arch_Model`'s exception as Sail's. -/
def excToSail : RV32_Arch_Model.ExceptionType → ExceptionType
  | .E_Fetch_Addr_Align => .E_Fetch_Addr_Align ()
  | .E_Fetch_Access_Fault => .E_Fetch_Access_Fault ()
  | .E_Illegal_Instr => .E_Illegal_Instr ()
  | .E_Breakpoint => .E_Breakpoint ()
  | .E_Load_Addr_Align => .E_Load_Addr_Align ()
  | .E_Load_Access_Fault => .E_Load_Access_Fault ()
  | .E_SAMO_Addr_Align => .E_SAMO_Addr_Align ()
  | .E_SAMO_Access_Fault => .E_SAMO_Access_Fault ()
  | .E_U_EnvCall => .E_U_EnvCall ()
  | .E_S_EnvCall => .E_S_EnvCall ()
  | .E_M_EnvCall => .E_M_EnvCall ()

/-- `RV32_Arch_Model`'s control result as Sail's (`ext` is always `none` here). -/
def ctlToSail : RV32_Arch_Model.ctl_result → ctl_result
  | .CTL_TRAP e => .CTL_TRAP { trap := excToSail e.trap, excinfo := e.excinfo, ext := none }
  | .CTL_SRET => .CTL_SRET ()
  | .CTL_MRET => .CTL_MRET ()

/-- `RV32_Arch_Model`'s execution result as Sail's. -/
def resToSail : RV32_Arch_Model.ExecutionResult → ExecutionResult
  | .Retire_Success => .Retire_Success ()
  | .Enter_Wait .WAIT_WFI => .Enter_Wait .WAIT_WFI
  | .Illegal_Instruction => .Illegal_Instruction ()
  | .Trap p ctl pc => .Trap (privToSail p, ctlToSail ctl, pc)
  | .Memory_Exception v e => .Memory_Exception (.Virtaddr v, excToSail e)

/-- Sail's `wX_bits` always succeeds, with `setX`. -/
theorem wX_bits_eq (s : St) (b : BitVec 5) (v : BitVec 32) :
    wX_bits (regidx.Regidx b) v s = EStateM.Result.ok () (setX s b.toNat v) := by
  have := wX_eq s b.toNat b.isLt v
  simpa [wX_bits, Sail.BitVec.toNatInt] using this

/-- What a bridge lemma for one instruction says: Sail's `execute` on the instruction's image
returns `RV32_Arch_Model`'s result (as Sail's) and a state that holds `RV32_Arch_Model`'s new machine, and leaves the
frame alone. -/
def ExecRel (a : RV32_Arch_Model.Machine) (s : St) (i : RV32_Arch_Model.Instr) : Prop :=
  ∃ s', execute (Instr.toSail i) s = EStateM.Result.ok (resToSail (RV32_Arch_Model.execute a i).1) s' ∧
    Rel (RV32_Arch_Model.execute a i).2 s' ∧ Frame s s'

/-- `ExecRel` with `RV32_Arch_Model`'s hand-written bodies (`RV32_Arch_Model.execute_eq_hand`, milestone G5a): the form the
per-family lemmas of M2.4 (`ExecAlu.lean`, `ExecMem.lean`, `ExecCtl.lean`) are proved in. -/
theorem execRel_hand {a : RV32_Arch_Model.Machine} {s : St} {i : RV32_Arch_Model.Instr} :
    ExecRel a s i ↔ ∃ s', execute (Instr.toSail i) s = EStateM.Result.ok (resToSail (RV32_Arch_Model.execute_hand a i).1) s' ∧
      Rel (RV32_Arch_Model.execute_hand a i).2 s' ∧ Frame s s' := by
  simp only [ExecRel, RV32_Arch_Model.execute_eq_hand]

end LIFTRV32Sail.Sail_Bridge
