/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `RV32_Arch_Model`: the types

`RV32_Arch_Model` is a plain model of the RV32IMC configuration of Sail RISC-V (`Sail/model`, prefix
`LeanRV32IMC`), written over `BitVec`, `Nat` and `Bool`. It mirrors Sail's model one function at a
time: `RV32_Arch_Model.execute_ITYPE` is Sail's `execute_ITYPE`, `RV32_Arch_Model.legalize_mstatus` is Sail's
`legalize_mstatus`, and so on, with the same case structure. Each bridge lemma of milestone M2.4
should then be an unfolding.

This module holds the types. They are Sail's types (`LeanRV32IMC/Defs.lean`), restricted to what
this configuration can produce, with Sail's constructor names, so that `Instr.toSail` is a renaming.
It also holds the bit-field helpers that the other modules share.

Licence of the copied parts: the field positions and the small pure helpers below are copied from
the generated model, which is Sail RISC-V's (BSD-2-Clause, `Sail/LICENCE.sail-riscv`).
-/
import LIFTRV.Arch

namespace LIFTRV32Sail.RV32_Arch_Model

/-! ## Instructions (Sail's `instruction`, the constructors this configuration decodes) -/

/-- Sail's `uop`. -/
inductive uop where | LUI | AUIPC
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `bop`. -/
inductive bop where | BEQ | BNE | BLT | BGE | BLTU | BGEU
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `iop`. -/
inductive iop where | ADDI | SLTI | SLTIU | XORI | ORI | ANDI
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `sop`. -/
inductive sop where | SLLI | SRLI | SRAI
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `rop`. -/
inductive rop where | ADD | SUB | SLL | SLT | SLTU | XOR | SRL | SRA | OR | AND
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `csrop`. -/
inductive csrop where | CSRRW | CSRRS | CSRRC
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `mul_op`. -/
structure mul_op where
  high       : Bool
  signed_rs1 : Bool
  signed_rs2 : Bool
  deriving Repr, DecidableEq, Inhabited

/-- A register index (Sail's `regidx`: 5 bits, since the E base is off). -/
abbrev regidx := BitVec 5

/-- A compressed register index (Sail's `cregidx`: 3 bits, the registers x8..x15). -/
abbrev cregidx := BitVec 3

/-- The instructions this configuration decodes: Sail's `instruction` constructors for RV32I, M,
Zicsr, Zifencei and C (Zca), with Sail's names and fields. Sail's constructors for RV64 (`ADDIW`,
`RTYPEW`, `SHIFTIWOP`, `MULW`, `DIVW`, `REMW`, and the compressed `C_LD`, `C_SD`, `C_ADDIW`, `C_SUBW`,
`C_ADDW`, `C_LDSP`, `C_SDSP`), for virtual memory (`SFENCE_VMA`) and for Zicfilp (`LPAD`) are never
decoded here, so they are left out.

The compressed instructions (milestone M4) are Sail's RV32 C constructors, `C_NOP` to `C_ADD`, and
`C_ILLEGAL` (the encodings no pattern takes, the all-zero half-word among them). `C_UNSUPPORTED`
is not a Sail constructor: before M4's C slice every other compressed half-word decoded to it and
`RV32_Arch_Model` stopped there. No decoder returns it any more (`ext_decode_compressed_ne_unsupported`); it is
kept, unused, so that no existing statement changes. -/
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
  | FENCE (pred : BitVec 4) (succ : BitVec 4)
  | FENCE_TSO
  | ECALL
  | MRET
  | SRET
  | EBREAK
  | WFI
  | FENCE_RESERVED (fm : BitVec 4) (pred : BitVec 4) (succ : BitVec 4) (rs : regidx) (rd : regidx)
  | FENCEI_RESERVED (imm : BitVec 12) (rs : regidx) (rd : regidx)
  | MUL (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : mul_op)
  | DIV (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool)
  | REM (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool)
  | CSRReg (csr : BitVec 12) (rs1 : regidx) (rd : regidx) (op : csrop)
  | CSRImm (csr : BitVec 12) (imm : BitVec 5) (rd : regidx) (op : csrop)
  | FENCEI
  | ILLEGAL (s : BitVec 32)
  | C_ILLEGAL (s : BitVec 16)
  | C_NOP (imm : BitVec 6)
  | C_ADDI4SPN (rdc : cregidx) (nzimm : BitVec 8)
  | C_LW (uimm : BitVec 5) (rsc : cregidx) (rdc : cregidx)
  | C_SW (uimm : BitVec 5) (rsc1 : cregidx) (rsc2 : cregidx)
  | C_ADDI (imm : BitVec 6) (rsd : regidx)
  | C_JAL (imm : BitVec 11)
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
  | C_J (imm : BitVec 11)
  | C_BEQZ (imm : BitVec 8) (rs : cregidx)
  | C_BNEZ (imm : BitVec 8) (rs : cregidx)
  | C_SLLI (shamt : BitVec 6) (rsd : regidx)
  | C_LWSP (uimm : BitVec 6) (rd : regidx)
  | C_SWSP (uimm : BitVec 6) (rs2 : regidx)
  | C_JR (rs1 : regidx)
  | C_JALR (rs1 : regidx)
  | C_MV (rd : regidx) (rs2 : regidx)
  | C_EBREAK
  | C_ADD (rsd : regidx) (rs2 : regidx)
  /-- not a Sail constructor; unused since M4's C slice (kept so that no statement changes) -/
  | C_UNSUPPORTED (s : BitVec 16)
  deriving Repr, DecidableEq, Inhabited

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
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `exceptionType_bits_forwards`: the cause code. -/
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

/-- Sail's `InterruptType`, the interrupts `findPendingInterrupt` returns. -/
inductive InterruptType where
  | I_S_Software
  | I_M_Software
  | I_S_Timer
  | I_M_Timer
  | I_S_External
  | I_M_External
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `interruptType_bits_forwards`: the cause code. -/
def interruptType_bits_forwards : InterruptType → BitVec 6
  | .I_S_Software => 0b000001#6
  | .I_M_Software => 0b000011#6
  | .I_S_Timer => 0b000101#6
  | .I_M_Timer => 0b000111#6
  | .I_S_External => 0b001001#6
  | .I_M_External => 0b001011#6

/-- Sail's `AccessType Unit`, without `ReadWrite` (only atomics use it). -/
inductive AccessType where
  | Read
  | Write
  | InstructionFetch
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `WaitReason`. Only `WFI` exists here (the other two come with Zawrs). -/
inductive WaitReason where | WAIT_WFI
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `sync_exception` (its `ext` field is always `none` here). -/
structure sync_exception where
  trap    : ExceptionType
  excinfo : Option (BitVec 32)
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `ctl_result`. -/
inductive ctl_result where
  | CTL_TRAP (e : sync_exception)
  | CTL_SRET
  | CTL_MRET
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `Result`. -/
inductive Result (α ε : Type) where
  | Ok (a : α)
  | Err (e : ε)
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `ExecutionResult`, without the `Ext_*` failures: the extension hooks of this
configuration never fail. -/
inductive ExecutionResult where
  | Retire_Success
  | Enter_Wait (wr : WaitReason)
  | Illegal_Instruction
  | Trap (priv : LIFTRV.Priv) (ctl : ctl_result) (pc : BitVec 32)
  | Memory_Exception (vaddr : BitVec 32) (e : ExceptionType)
  deriving Repr, Inhabited

/-- Sail's `FetchResult`, without `F_Ext_Error` (the fetch hook never fails here). -/
inductive FetchResult where
  | F_Base (w : BitVec 32)
  | F_RVC (h : BitVec 16)
  | F_Error (e : ExceptionType) (addr : BitVec 32)
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `Step`, without `Step_Ext_Fetch_Failure` and `Step_Waiting` (the hart never waits:
`wait_is_nop WAIT_WFI`). `Step_Unsupported_C` is `RV32_Arch_Model`'s own: a compressed instruction it did not
model before M4's C slice; no step gives it any more (`try_step_ne_unsupported`). -/
inductive Step where
  | Step_Pending_Interrupt (i : InterruptType) (p : LIFTRV.Priv)
  | Step_Fetch_Failure (vaddr : BitVec 32) (e : ExceptionType)
  | Step_Execute (r : ExecutionResult) (instbits : BitVec 32)
  | Step_Unsupported_C (h : BitVec 16)
  deriving Repr, Inhabited

/-! ## Bit fields

Sail's `extractLsb` is core's `BitVec.extractLsb hi lo`. Sail's `updateSubrange x hi lo y` writes
`y` into bits `hi..lo` of `x`; `updateSubrange` below computes the same value. -/

/-- Bits `hi..lo` of `x` replaced by `y`. -/
def updateSubrange {w : Nat} (x : BitVec w) (hi lo : Nat) (y : BitVec (hi - lo + 1)) : BitVec w :=
  (x &&& ~~~(((BitVec.allOnes (hi - lo + 1)).zeroExtend w) <<< lo)) ||| ((y.zeroExtend w) <<< lo)

/-- Sail's `bool_to_bits`. -/
def bool_to_bits (b : Bool) : BitVec 1 := if b then 1#1 else 0#1

/-- Bit `i` of `x`, as Sail's `BitVec.access`. -/
def access {w : Nat} (x : BitVec w) (i : Nat) : BitVec 1 := BitVec.ofBool x[i]!

-- The CSR fields this configuration reads or writes. Positions copied from the generated model
-- (`SysRegs.lean`, `Types.lean`; Sail RISC-V, BSD-2-Clause). In RV32 `mstatus` is 64 bits: the
-- architectural `mstatus` is its low half and `mstatush` its high half.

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
def _update_Mstatus_SD (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 31 31 x
def _update_Mstatus_MPELP (v : BitVec 64) (x : BitVec 1) : BitVec 64 := updateSubrange v 41 41 x

def _get_Misa_A (v : BitVec 32) : BitVec 1 := v.extractLsb 0 0
def _get_Misa_B (v : BitVec 32) : BitVec 1 := v.extractLsb 1 1
def _get_Misa_C (v : BitVec 32) : BitVec 1 := v.extractLsb 2 2
def _get_Misa_D (v : BitVec 32) : BitVec 1 := v.extractLsb 3 3
def _get_Misa_E (v : BitVec 32) : BitVec 1 := v.extractLsb 4 4
def _get_Misa_F (v : BitVec 32) : BitVec 1 := v.extractLsb 5 5
def _get_Misa_H (v : BitVec 32) : BitVec 1 := v.extractLsb 7 7
def _get_Misa_M (v : BitVec 32) : BitVec 1 := v.extractLsb 12 12
def _get_Misa_S (v : BitVec 32) : BitVec 1 := v.extractLsb 18 18
def _get_Misa_U (v : BitVec 32) : BitVec 1 := v.extractLsb 20 20
def _get_Misa_V (v : BitVec 32) : BitVec 1 := v.extractLsb 21 21

def _update_Misa_A (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 0 0 x
def _update_Misa_B (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 1 1 x
def _update_Misa_C (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 2 2 x
def _update_Misa_D (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 3 3 x
def _update_Misa_E (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 4 4 x
def _update_Misa_F (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 5 5 x
def _update_Misa_H (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 7 7 x
def _update_Misa_I (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 8 8 x
def _update_Misa_M (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 12 12 x
def _update_Misa_S (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 18 18 x
def _update_Misa_U (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 20 20 x
def _update_Misa_V (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 21 21 x
def _update_Misa_MXL (v : BitVec 32) (x : BitVec 2) : BitVec 32 := updateSubrange v 31 30 x

def _get_Minterrupts_SSI (v : BitVec 32) : BitVec 1 := v.extractLsb 1 1
def _get_Minterrupts_MSI (v : BitVec 32) : BitVec 1 := v.extractLsb 3 3
def _get_Minterrupts_STI (v : BitVec 32) : BitVec 1 := v.extractLsb 5 5
def _get_Minterrupts_MTI (v : BitVec 32) : BitVec 1 := v.extractLsb 7 7
def _get_Minterrupts_SEI (v : BitVec 32) : BitVec 1 := v.extractLsb 9 9
def _get_Minterrupts_MEI (v : BitVec 32) : BitVec 1 := v.extractLsb 11 11

def _update_Minterrupts_SSI (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 1 1 x
def _update_Minterrupts_MSI (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 3 3 x
def _update_Minterrupts_STI (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 5 5 x
def _update_Minterrupts_MTI (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 7 7 x
def _update_Minterrupts_SEI (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 9 9 x
def _update_Minterrupts_MEI (v : BitVec 32) (x : BitVec 1) : BitVec 32 := updateSubrange v 11 11 x

def _get_Mtvec_Base (v : BitVec 32) : BitVec 30 := v.extractLsb 31 2
def _get_Mtvec_Mode (v : BitVec 32) : BitVec 2 := v.extractLsb 1 0
def _update_Mtvec_Mode (v : BitVec 32) (x : BitVec 2) : BitVec 32 := updateSubrange v 1 0 x

def _get_Mcause_IsInterrupt (v : BitVec 32) : BitVec 1 := v.extractLsb 31 31
def _get_Mcause_Cause (v : BitVec 32) : BitVec 31 := v.extractLsb 30 0

def _get_Counterin_CY (v : BitVec 32) : BitVec 1 := v.extractLsb 0 0
def _get_Counterin_IR (v : BitVec 32) : BitVec 1 := v.extractLsb 2 2

/-- Sail's `TrapVectorMode`. -/
inductive TrapVectorMode where | TV_Direct | TV_Vector | TV_Reserved
  deriving Repr, DecidableEq, Inhabited

/-- Sail's `trapVectorMode_of_bits`. -/
def trapVectorMode_of_bits (m : BitVec 2) : TrapVectorMode :=
  if m = 0b00#2 then .TV_Direct else if m = 0b01#2 then .TV_Vector else .TV_Reserved

end LIFTRV32Sail.RV32_Arch_Model
