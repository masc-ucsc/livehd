/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, the bridge: `Arch`'s instructions and results as Sail's

`Arch`'s types (`Arch/Types.lean`) are Sail's, restricted to this configuration, with Sail's
constructor names. The maps below are renamings: `Instr.toSail` wraps register indices in Sail's
`regidx`, widens the load and store width to Sail's `Int`, and adds Sail's `Unit` arguments.

`C_UNSUPPORTED` (a compressed instruction `Arch` does not model yet) has no Sail image; it maps to
Sail's `C_ILLEGAL`. `Arch.ext_decode` never returns it (only `ext_decode_compressed` does).
-/
import LIFTRVSail.Bridge.Rel

namespace LIFTRVSail.Bridge

open PreSail LeanRV32IMC.Functions

def uopToSail : Arch.uop → uop
  | .LUI => .LUI
  | .AUIPC => .AUIPC

def bopToSail : Arch.bop → bop
  | .BEQ => .BEQ
  | .BNE => .BNE
  | .BLT => .BLT
  | .BGE => .BGE
  | .BLTU => .BLTU
  | .BGEU => .BGEU

def iopToSail : Arch.iop → iop
  | .ADDI => .ADDI
  | .SLTI => .SLTI
  | .SLTIU => .SLTIU
  | .XORI => .XORI
  | .ORI => .ORI
  | .ANDI => .ANDI

def sopToSail : Arch.sop → sop
  | .SLLI => .SLLI
  | .SRLI => .SRLI
  | .SRAI => .SRAI

def ropToSail : Arch.rop → rop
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

def csropToSail : Arch.csrop → csrop
  | .CSRRW => .CSRRW
  | .CSRRS => .CSRRS
  | .CSRRC => .CSRRC

def mulopToSail (m : Arch.mul_op) : mul_op :=
  { high := m.high, signed_rs1 := m.signed_rs1, signed_rs2 := m.signed_rs2 }

/-- `Arch`'s instruction as Sail's. -/
def Instr.toSail : Arch.Instr → instruction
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
  | .C_UNSUPPORTED h => .C_ILLEGAL h

/-- `Arch`'s exception as Sail's. -/
def excToSail : Arch.ExceptionType → ExceptionType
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

/-- `Arch`'s control result as Sail's (`ext` is always `none` here). -/
def ctlToSail : Arch.ctl_result → ctl_result
  | .CTL_TRAP e => .CTL_TRAP { trap := excToSail e.trap, excinfo := e.excinfo, ext := none }
  | .CTL_SRET => .CTL_SRET ()
  | .CTL_MRET => .CTL_MRET ()

/-- `Arch`'s execution result as Sail's. -/
def resToSail : Arch.ExecutionResult → ExecutionResult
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
returns `Arch`'s result (as Sail's) and a state that holds `Arch`'s new machine, and leaves the
frame alone. -/
def ExecRel (a : Arch.Machine) (s : St) (i : Arch.Instr) : Prop :=
  ∃ s', execute (Instr.toSail i) s = EStateM.Result.ok (resToSail (Arch.execute a i).1) s' ∧
    Rel (Arch.execute a i).2 s' ∧ Frame s s'

end LIFTRVSail.Bridge
