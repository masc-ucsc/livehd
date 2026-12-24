/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1 on RV64 (G5c), `RV64_Arch_Model`: the types

`RV64_Arch_Model` for RV64 is a plain model of the RV64IMAC configuration of Sail RISC-V with Machine, Supervisor and
User modes and Sv39 (`Sail/model/LeanRV64IMAC`, `Sail/intake/configs/rv64imac_lift.json`), over `BitVec`, `Nat`
and `Bool`. As route 1's RV32 `RV32_Arch_Model`
(`LIFTRV32Sail/RV32_Arch_Model`), it mirrors Sail by name. Since G5a its instruction bodies are not written by hand:
they are `ISem` terms read off Sail's own `execute_*` (`LIFTRV64Sail/ISemTerms.lean`, generated); this module
and the other `RV64_Arch_Model` modules are the control layer.

This module holds the types: Sail's types (`LeanRV64IMAC/Defs.lean`) restricted to what this configuration
produces, with Sail's constructor names, and the bit-field helpers. The privilege type is the RISC-V routes'
shared `LIFTRV.Priv`.

Licence of the copied parts: the field positions are copied from the generated model, which is Sail RISC-V's
(BSD-2-Clause, `Sail/LICENCE.sail-riscv`).
-/
import LIFTRV.Arch

namespace LIFTRV64Sail.RV64_Arch_Model

/-! ## Instructions (Sail's `instruction`, the constructors this configuration decodes) -/

inductive uop where | LUI | AUIPC
  deriving Repr, DecidableEq, Inhabited
inductive bop where | BEQ | BNE | BLT | BGE | BLTU | BGEU
  deriving Repr, DecidableEq, Inhabited
inductive iop where | ADDI | SLTI | SLTIU | XORI | ORI | ANDI
  deriving Repr, DecidableEq, Inhabited
inductive sop where | SLLI | SRLI | SRAI
  deriving Repr, DecidableEq, Inhabited
inductive rop where | ADD | SUB | SLL | SLT | SLTU | XOR | SRL | SRA | OR | AND
  deriving Repr, DecidableEq, Inhabited
inductive ropw where | ADDW | SUBW | SLLW | SRLW | SRAW
  deriving Repr, DecidableEq, Inhabited
inductive sopw where | SLLIW | SRLIW | SRAIW
  deriving Repr, DecidableEq, Inhabited
inductive csrop where | CSRRW | CSRRS | CSRRC
  deriving Repr, DecidableEq, Inhabited
/-- Sail's `amoop` (AMOCAS needs Zacas, off here: never decoded). -/
inductive amoop where | AMOSWAP | AMOADD | AMOXOR | AMOAND | AMOOR | AMOMIN | AMOMAX | AMOMINU | AMOMAXU | AMOCAS
  deriving Repr, DecidableEq, Inhabited

structure mul_op where
  high       : Bool
  signed_rs1 : Bool
  signed_rs2 : Bool
  deriving Repr, DecidableEq, Inhabited

abbrev regidx := BitVec 5
abbrev cregidx := BitVec 3

/-- The instructions this configuration decodes: Sail's `instruction` constructors for RV64I, M, A (Zaamo,
Zalrsc), Zicsr, Zifencei, Zca and S (`SFENCE_VMA`), with Sail's names and fields (widths in bytes as `Nat`). Not
here: `LPAD` (Zicfilp), `C_JAL` (RV32 only). -/
inductive Instr where
  | UTYPE (imm : BitVec 20) (rd : regidx) (op : uop)
  | JAL (imm : BitVec 21) (rd : regidx)
  | JALR (imm : BitVec 12) (rs1 : regidx) (rd : regidx)
  | BTYPE (imm : BitVec 13) (rs2 : regidx) (rs1 : regidx) (op : bop)
  | ITYPE (imm : BitVec 12) (rs1 : regidx) (rd : regidx) (op : iop)
  | SHIFTIOP (shamt : BitVec 6) (rs1 : regidx) (rd : regidx) (op : sop)
  | RTYPE (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : rop)
  | LOAD (imm : BitVec 12) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) (width : Nat)
  | STORE (imm : BitVec 12) (rs2 : regidx) (rs1 : regidx) (width : Nat)
  | ADDIW (imm : BitVec 12) (rs1 : regidx) (rd : regidx)
  | RTYPEW (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : ropw)
  | SHIFTIWOP (shamt : BitVec 5) (rs1 : regidx) (rd : regidx) (op : sopw)
  | FENCE (pred : BitVec 4) (succ : BitVec 4)
  | FENCE_TSO
  | ECALL
  | MRET
  | SRET
  | EBREAK
  | WFI
  | SFENCE_VMA (rs1 : regidx) (rs2 : regidx)
  | FENCE_RESERVED (fm : BitVec 4) (pred : BitVec 4) (succ : BitVec 4) (rs : regidx) (rd : regidx)
  | FENCEI_RESERVED (imm : BitVec 12) (rs : regidx) (rd : regidx)
  | AMO (op : amoop) (aq : Bool) (rl : Bool) (rs2 : regidx) (rs1 : regidx) (width : Nat) (rd : regidx)
  | LOADRES (aq : Bool) (rl : Bool) (rs1 : regidx) (width : Nat) (rd : regidx)
  | STORECON (aq : Bool) (rl : Bool) (rs2 : regidx) (rs1 : regidx) (width : Nat) (rd : regidx)
  | MUL (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : mul_op)
  | DIV (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool)
  | REM (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool)
  | MULW (rs2 : regidx) (rs1 : regidx) (rd : regidx)
  | DIVW (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool)
  | REMW (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool)
  | CSRReg (csr : BitVec 12) (rs1 : regidx) (rd : regidx) (op : csrop)
  | CSRImm (csr : BitVec 12) (imm : BitVec 5) (rd : regidx) (op : csrop)
  | FENCEI
  | ILLEGAL (s : BitVec 32)
  | C_ILLEGAL (s : BitVec 16)
  | C_NOP (imm : BitVec 6)
  | C_ADDI4SPN (rdc : cregidx) (nzimm : BitVec 8)
  | C_LW (uimm : BitVec 5) (rsc : cregidx) (rdc : cregidx)
  | C_LD (uimm : BitVec 5) (rsc : cregidx) (rdc : cregidx)
  | C_SW (uimm : BitVec 5) (rsc1 : cregidx) (rsc2 : cregidx)
  | C_SD (uimm : BitVec 5) (rsc1 : cregidx) (rsc2 : cregidx)
  | C_ADDI (imm : BitVec 6) (rsd : regidx)
  | C_ADDIW (imm : BitVec 6) (rsd : regidx)
  | C_LI (imm : BitVec 6) (rd : regidx)
  | C_ADDI16SP (imm : BitVec 6)
  | C_LUI (imm : BitVec 6) (rd : regidx)
  | C_SRLI (shamt : BitVec 6) (rsd : cregidx)
  | C_SRAI (shamt : BitVec 6) (rsd : cregidx)
  | C_ANDI (imm : BitVec 6) (rsd : cregidx)
  | C_SUB (rsd : cregidx) (rs2 : cregidx)
  | C_XOR (rsd : cregidx) (rs2 : cregidx)
  | C_OR (rsd : cregidx) (rs2 : cregidx)
  | C_AND (rsd : cregidx) (rs2 : cregidx)
  | C_SUBW (rsd : cregidx) (rs2 : cregidx)
  | C_ADDW (rsd : cregidx) (rs2 : cregidx)
  | C_J (imm : BitVec 11)
  | C_BEQZ (imm : BitVec 8) (rs : cregidx)
  | C_BNEZ (imm : BitVec 8) (rs : cregidx)
  | C_SLLI (shamt : BitVec 6) (rsd : regidx)
  | C_LWSP (uimm : BitVec 6) (rd : regidx)
  | C_LDSP (uimm : BitVec 6) (rd : regidx)
  | C_SWSP (uimm : BitVec 6) (rs2 : regidx)
  | C_SDSP (uimm : BitVec 6) (rs2 : regidx)
  | C_JR (rs1 : regidx)
  | C_JALR (rs1 : regidx)
  | C_MV (rd : regidx) (rs2 : regidx)
  | C_EBREAK
  | C_ADD (rsd : regidx) (rs2 : regidx)
  deriving Repr, DecidableEq, Inhabited

/-- Is the instruction a compressed one (its `execute` is Sail's `execute_C_*`)? -/
def Instr.isC : Instr → Bool
  | .C_ILLEGAL _ | .C_NOP _ | .C_ADDI4SPN _ _ | .C_LW _ _ _ | .C_LD _ _ _ | .C_SW _ _ _ | .C_SD _ _ _
  | .C_ADDI _ _ | .C_ADDIW _ _ | .C_LI _ _ | .C_ADDI16SP _ | .C_LUI _ _ | .C_SRLI _ _ | .C_SRAI _ _
  | .C_ANDI _ _ | .C_SUB _ _ | .C_XOR _ _ | .C_OR _ _ | .C_AND _ _ | .C_SUBW _ _ | .C_ADDW _ _ | .C_J _
  | .C_BEQZ _ _ | .C_BNEZ _ _ | .C_SLLI _ _ | .C_LWSP _ _ | .C_LDSP _ _ | .C_SWSP _ _ | .C_SDSP _ _ | .C_JR _
  | .C_JALR _ | .C_MV _ _ | .C_EBREAK | .C_ADD _ _ => true
  | _ => false

/-! ## Traps, results and steps -/

/-- Sail's `ExceptionType`, the exceptions this configuration raises. -/
inductive ExceptionType where
  | E_Fetch_Addr_Align
  | E_Fetch_Access_Fault
  | E_Illegal_Instr
  | E_Breakpoint
  | E_Load_Addr_Align
  | E_Load_Access_Fault
  | E_SAMO_Addr_Align
  | E_SAMO_Access_Fault
  | E_U_EnvCall
  | E_S_EnvCall
  | E_M_EnvCall
  | E_Fetch_Page_Fault
  | E_Load_Page_Fault
  | E_SAMO_Page_Fault
  deriving Repr, DecidableEq, Inhabited

def exceptionType_bits_forwards : ExceptionType → BitVec 6
  | .E_Fetch_Addr_Align => 0b000000#6
  | .E_Fetch_Access_Fault => 0b000001#6
  | .E_Illegal_Instr => 0b000010#6
  | .E_Breakpoint => 0b000011#6
  | .E_Load_Addr_Align => 0b000100#6
  | .E_Load_Access_Fault => 0b000101#6
  | .E_SAMO_Addr_Align => 0b000110#6
  | .E_SAMO_Access_Fault => 0b000111#6
  | .E_U_EnvCall => 0b001000#6
  | .E_S_EnvCall => 0b001001#6
  | .E_M_EnvCall => 0b001011#6
  | .E_Fetch_Page_Fault => 0b001100#6
  | .E_Load_Page_Fault => 0b001101#6
  | .E_SAMO_Page_Fault => 0b001111#6

inductive InterruptType where
  | I_S_Software | I_M_Software | I_S_Timer | I_M_Timer | I_S_External | I_M_External
  deriving Repr, DecidableEq, Inhabited

def interruptType_bits_forwards : InterruptType → BitVec 6
  | .I_S_Software => 0b000001#6
  | .I_M_Software => 0b000011#6
  | .I_S_Timer => 0b000101#6
  | .I_M_Timer => 0b000111#6
  | .I_S_External => 0b001001#6
  | .I_M_External => 0b001011#6

/-- Sail's `AccessType Unit`. `ReadWrite` is the AMOs'. -/
inductive AccessType where
  | Read
  | Write
  | ReadWrite
  | InstructionFetch
  deriving Repr, DecidableEq, Inhabited

inductive WaitReason where | WAIT_WFI
  deriving Repr, DecidableEq, Inhabited

structure sync_exception where
  trap    : ExceptionType
  excinfo : Option (BitVec 64)
  deriving Repr, DecidableEq, Inhabited

inductive ctl_result where
  | CTL_TRAP (e : sync_exception)
  | CTL_SRET
  | CTL_MRET
  deriving Repr, DecidableEq, Inhabited

inductive Result (α ε : Type) where
  | Ok (a : α)
  | Err (e : ε)
  deriving Repr, DecidableEq, Inhabited

inductive ExecutionResult where
  | Retire_Success
  | Enter_Wait (wr : WaitReason)
  | Illegal_Instruction
  | Trap (priv : LIFTRV.Priv) (ctl : ctl_result) (pc : BitVec 64)
  | Memory_Exception (vaddr : BitVec 64) (e : ExceptionType)
  deriving Repr, Inhabited

inductive FetchResult where
  | F_Base (w : BitVec 32)
  | F_RVC (h : BitVec 16)
  | F_Error (e : ExceptionType) (addr : BitVec 64)
  deriving Repr, DecidableEq, Inhabited

inductive Step where
  | Step_Pending_Interrupt (i : InterruptType) (p : LIFTRV.Priv)
  | Step_Fetch_Failure (vaddr : BitVec 64) (e : ExceptionType)
  | Step_Execute (r : ExecutionResult) (instbits : BitVec 32)
  deriving Repr, Inhabited

/-! ## Bit fields -/

/-- Bits `hi..lo` of `x` replaced by `y` (Sail's `updateSubrange`). -/
def updateSubrange {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) : BitVec w :=
  (x &&& ~~~(((BitVec.allOnes (hi - lo + 1)).zeroExtend w) <<< lo)) ||| ((y.zeroExtend w) <<< lo)

def bool_to_bits (b : Bool) : BitVec 1 := if b then 1#1 else 0#1

/-- Bit `i` of `x`, as Sail's `BitVec.access`. -/
def access {w : Nat} (x : BitVec w) (i : Nat) : BitVec 1 := BitVec.ofBool (x.getLsbD i)

-- mstatus (64 bits in RV64; the same positions as RV32's 64-bit mstatus, SXL/UXL at 35..32 stay 0 here)
def _get_Mstatus_SIE (v : BitVec 64) : BitVec 1 := v.extractLsb 1 1
def _get_Mstatus_MIE (v : BitVec 64) : BitVec 1 := v.extractLsb 3 3
def _get_Mstatus_SPIE (v : BitVec 64) : BitVec 1 := v.extractLsb 5 5
def _get_Mstatus_MPIE (v : BitVec 64) : BitVec 1 := v.extractLsb 7 7
def _get_Mstatus_SPP (v : BitVec 64) : BitVec 1 := v.extractLsb 8 8
def _get_Mstatus_VS (v : BitVec 64) : BitVec 2 := v.extractLsb 10 9
def _get_Mstatus_MPP (v : BitVec 64) : BitVec 2 := v.extractLsb 12 11
def _get_Mstatus_FS (v : BitVec 64) : BitVec 2 := v.extractLsb 14 13
def _get_Mstatus_XS (v : BitVec 64) : BitVec 2 := v.extractLsb 16 15
def _get_Mstatus_MPRV (v : BitVec 64) : BitVec 1 := v.extractLsb 17 17
def _get_Mstatus_SUM (v : BitVec 64) : BitVec 1 := v.extractLsb 18 18
def _get_Mstatus_MXR (v : BitVec 64) : BitVec 1 := v.extractLsb 19 19
def _get_Mstatus_TVM (v : BitVec 64) : BitVec 1 := v.extractLsb 20 20
def _get_Mstatus_TW (v : BitVec 64) : BitVec 1 := v.extractLsb 21 21
def _get_Mstatus_TSR (v : BitVec 64) : BitVec 1 := v.extractLsb 22 22
def _get_Mstatus_SPELP (v : BitVec 64) : BitVec 1 := v.extractLsb 23 23
def _get_Mstatus_MPELP (v : BitVec 64) : BitVec 1 := v.extractLsb 41 41
def _get_Mstatus_UXL (v : BitVec 64) : BitVec 2 := v.extractLsb 33 32
def _get_Mstatus_SXL (v : BitVec 64) : BitVec 2 := v.extractLsb 35 34
def _get_Mstatus_SD (v : BitVec 64) : BitVec 1 := v.extractLsb 63 63

def _update_Mstatus_SIE (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 1 1 x
def _update_Mstatus_MIE (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 3 3 x
def _update_Mstatus_SPIE (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 5 5 x
def _update_Mstatus_MPIE (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 7 7 x
def _update_Mstatus_SPP (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 8 8 x
def _update_Mstatus_VS (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 10 9 x
def _update_Mstatus_MPP (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 12 11 x
def _update_Mstatus_FS (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 14 13 x
def _update_Mstatus_XS (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 16 15 x
def _update_Mstatus_MPRV (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 17 17 x
def _update_Mstatus_SUM (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 18 18 x
def _update_Mstatus_MXR (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 19 19 x
def _update_Mstatus_TVM (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 20 20 x
def _update_Mstatus_TW (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 21 21 x
def _update_Mstatus_TSR (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 22 22 x
def _update_Mstatus_SPELP (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 23 23 x
def _update_Mstatus_MPELP (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 41 41 x
/-- RV64's `SD` is bit 63 (RV32's bit 31). -/
def _update_Mstatus_SD (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 63 63 x
def _update_Mstatus_UXL (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 33 32 x
def _update_Mstatus_SXL (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 35 34 x

-- misa (64 bits; MXL at 63..62)
def _get_Misa_A (v : BitVec 64) : BitVec 1 := v.extractLsb 0 0
def _get_Misa_B (v : BitVec 64) : BitVec 1 := v.extractLsb 1 1
def _get_Misa_C (v : BitVec 64) : BitVec 1 := v.extractLsb 2 2
def _get_Misa_D (v : BitVec 64) : BitVec 1 := v.extractLsb 3 3
def _get_Misa_E (v : BitVec 64) : BitVec 1 := v.extractLsb 4 4
def _get_Misa_F (v : BitVec 64) : BitVec 1 := v.extractLsb 5 5
def _get_Misa_H (v : BitVec 64) : BitVec 1 := v.extractLsb 7 7
def _get_Misa_M (v : BitVec 64) : BitVec 1 := v.extractLsb 12 12
def _get_Misa_S (v : BitVec 64) : BitVec 1 := v.extractLsb 18 18
def _get_Misa_U (v : BitVec 64) : BitVec 1 := v.extractLsb 20 20
def _get_Misa_V (v : BitVec 64) : BitVec 1 := v.extractLsb 21 21

def _update_Misa_A (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 0 0 x
def _update_Misa_B (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 1 1 x
def _update_Misa_C (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 2 2 x
def _update_Misa_D (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 3 3 x
def _update_Misa_E (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 4 4 x
def _update_Misa_F (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 5 5 x
def _update_Misa_H (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 7 7 x
def _update_Misa_I (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 8 8 x
def _update_Misa_M (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 12 12 x
def _update_Misa_S (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 18 18 x
def _update_Misa_U (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 20 20 x
def _update_Misa_V (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 21 21 x
def _update_Misa_MXL (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 63 62 x

-- mie / mip (Sail's `Minterrupts`, 64 bits in RV64)
def _get_Minterrupts_SSI (v : BitVec 64) : BitVec 1 := v.extractLsb 1 1
def _get_Minterrupts_MSI (v : BitVec 64) : BitVec 1 := v.extractLsb 3 3
def _get_Minterrupts_STI (v : BitVec 64) : BitVec 1 := v.extractLsb 5 5
def _get_Minterrupts_MTI (v : BitVec 64) : BitVec 1 := v.extractLsb 7 7
def _get_Minterrupts_SEI (v : BitVec 64) : BitVec 1 := v.extractLsb 9 9
def _get_Minterrupts_MEI (v : BitVec 64) : BitVec 1 := v.extractLsb 11 11

def _update_Minterrupts_SSI (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 1 1 x
def _update_Minterrupts_MSI (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 3 3 x
def _update_Minterrupts_STI (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 5 5 x
def _update_Minterrupts_MTI (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 7 7 x
def _update_Minterrupts_SEI (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 9 9 x
def _update_Minterrupts_MEI (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 11 11 x

def _get_Mtvec_Base (v : BitVec 64) : BitVec 62 := v.extractLsb 63 2
def _get_Mtvec_Mode (v : BitVec 64) : BitVec 2 := v.extractLsb 1 0
def _update_Mtvec_Mode (v : BitVec 64) (x : BitVec 2) : BitVec 64 := updateSubrange v 1 0 x

def _get_Mcause_IsInterrupt (v : BitVec 64) : BitVec 1 := v.extractLsb 63 63
def _get_Mcause_Cause (v : BitVec 64) : BitVec 63 := v.extractLsb 62 0

def _get_Counterin_CY (v : BitVec 32) : BitVec 1 := v.extractLsb 0 0
def _get_Counterin_IR (v : BitVec 32) : BitVec 1 := v.extractLsb 2 2

-- sstatus (Sail's `Sstatus`, a view of mstatus: SD, UXL, SPELP, MXR, SUM, XS, FS, VS, SPP, SPIE, SIE)
def _get_Sstatus_UXL (v : BitVec 64) : BitVec 2 := v.extractLsb 33 32
def _get_Sstatus_SPELP (v : BitVec 64) : BitVec 1 := v.extractLsb 23 23
def _get_Sstatus_MXR (v : BitVec 64) : BitVec 1 := v.extractLsb 19 19
def _get_Sstatus_SUM (v : BitVec 64) : BitVec 1 := v.extractLsb 18 18
def _get_Sstatus_XS (v : BitVec 64) : BitVec 2 := v.extractLsb 16 15
def _get_Sstatus_FS (v : BitVec 64) : BitVec 2 := v.extractLsb 14 13
def _get_Sstatus_VS (v : BitVec 64) : BitVec 2 := v.extractLsb 10 9
def _get_Sstatus_SPP (v : BitVec 64) : BitVec 1 := v.extractLsb 8 8
def _get_Sstatus_SPIE (v : BitVec 64) : BitVec 1 := v.extractLsb 5 5
def _get_Sstatus_SIE (v : BitVec 64) : BitVec 1 := v.extractLsb 1 1

-- the S-mode interrupt view (Sail's `Sinterrupts`)
def _get_Sinterrupts_SEI (v : BitVec 64) : BitVec 1 := v.extractLsb 9 9
def _get_Sinterrupts_STI (v : BitVec 64) : BitVec 1 := v.extractLsb 5 5
def _get_Sinterrupts_SSI (v : BitVec 64) : BitVec 1 := v.extractLsb 1 1

-- satp (Sail's `Satp64`)
def _get_Satp64_Mode (v : BitVec 64) : BitVec 4 := v.extractLsb 63 60
def _get_Satp64_Asid (v : BitVec 64) : BitVec 16 := v.extractLsb 59 44
def _get_Satp64_PPN (v : BitVec 64) : BitVec 44 := v.extractLsb 43 0

-- menvcfg / senvcfg (only FIOM is writable in this configuration)
def _get_Envcfg_FIOM (v : BitVec 64) : BitVec 1 := v.extractLsb 0 0

-- PTE flags (Sail's `PTE_Flags`) and the PTE's extension bits (`PTE_Ext`)
def _get_PTE_Flags_D (v : BitVec 8) : BitVec 1 := v.extractLsb 7 7
def _get_PTE_Flags_A (v : BitVec 8) : BitVec 1 := v.extractLsb 6 6
def _get_PTE_Flags_G (v : BitVec 8) : BitVec 1 := v.extractLsb 5 5
def _get_PTE_Flags_U (v : BitVec 8) : BitVec 1 := v.extractLsb 4 4
def _get_PTE_Flags_X (v : BitVec 8) : BitVec 1 := v.extractLsb 3 3
def _get_PTE_Flags_W (v : BitVec 8) : BitVec 1 := v.extractLsb 2 2
def _get_PTE_Flags_R (v : BitVec 8) : BitVec 1 := v.extractLsb 1 1
def _get_PTE_Flags_V (v : BitVec 8) : BitVec 1 := v.extractLsb 0 0
def _update_PTE_Flags_D (v : BitVec 8) (x : BitVec 1) : BitVec 8 := updateSubrange v 7 7 x
def _update_PTE_Flags_A (v : BitVec 8) (x : BitVec 1) : BitVec 8 := updateSubrange v 6 6 x
def _get_PTE_Ext_N (v : BitVec 10) : BitVec 1 := v.extractLsb 9 9
def _get_PTE_Ext_PBMT (v : BitVec 10) : BitVec 2 := v.extractLsb 8 7
def _get_PTE_Ext_RSW_60t59b (v : BitVec 10) : BitVec 2 := v.extractLsb 6 5
def _get_PTE_Ext_reserved (v : BitVec 10) : BitVec 5 := v.extractLsb 4 0

inductive TrapVectorMode where | TV_Direct | TV_Vector | TV_Reserved
  deriving Repr, DecidableEq, Inhabited

def trapVectorMode_of_bits (m : BitVec 2) : TrapVectorMode :=
  if m = 0b00#2 then .TV_Direct else if m = 0b01#2 then .TV_Vector else .TV_Reserved

end LIFTRV64Sail.RV64_Arch_Model
