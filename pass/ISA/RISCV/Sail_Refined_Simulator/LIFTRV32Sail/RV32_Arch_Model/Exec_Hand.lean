/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `RV32_Arch_Model`: the hand-written instruction bodies (a cross-check since milestone G5a)

One function per Sail `execute_*` (`InstsEnd.lean`, `ZicsrInsts.lean`), with Sail's name, its
arguments in Sail's order, and its case structure, written by hand (milestone M2.1). Each takes the
machine and returns Sail's `ExecutionResult` with the new machine. `execute_hand` dispatches on the
instruction, as Sail's `execute` does.

**Since milestone G5a these bodies are not `RV32_Arch_Model`'s instructions.** `RV32_Arch_Model.execute`
(`Exec.lean`) runs the `ISem` terms read off Sail's own `execute_*` (`LIFTRV32Sail/ISemTerms.lean`,
generated). The bodies here stay as a cross-check: G1's reifier proof shows `execute_hand` equal to the
generated term on every instruction kind (`Exec.lean`: `execute_hand_eq_isem`, `execute_eq_hand`), and on
the instructions no decoder makes and no term covers (a load or store of a width other than 1, 2 or 4
bytes, LWU, the `mul_op` forms the decoder never gives, `C_UNSUPPORTED`) `execute` is `execute_hand`, so
that the statements made over every instruction keep their meaning. Proofs written against these bodies
before G5a use them through `execute_eq_hand`.

The integer arithmetic of M (MUL, MULH*, DIV, REM) is Sail's: on `Int`, then truncated to bits
(`to_bits_truncate`). Signed comparisons are Sail's too: on `BitVec.toInt`.

The compressed instructions (milestone M4) are Sail's `execute_C_*`: each but `execute_C_NOP` and
`C_ILLEGAL` calls a base `execute_*` with Sail's field transforms (a compressed register `i` is
x(8 + i), `creg2reg_idx`). `expandC` names that base instruction (`execute_expandC`).
-/
import LIFTRV32Sail.RV32_Arch_Model.Trap
import LIFTRV32Sail.RV32_Arch_Model.Decode

namespace LIFTRV32Sail.RV32_Arch_Model

open LIFTRV

/-- Sail's `RETIRE_SUCCESS`. -/
abbrev RETIRE_SUCCESS : ExecutionResult := .Retire_Success

/-- Sail's `to_bits_truncate`: the low `l` bits of an integer (Sail's `get_slice_int l n 0`, which
is `BitVec.ofInt l n`). -/
def to_bits_truncate (l : Nat) (n : Int) : BitVec l := BitVec.ofInt l n

/-- Sail's `shift_right_arith` (Sail's prelude, BSD-2-Clause): sign-extend by `shift` bits, then
take the top `n` bits. The generated code widens the result to `n` bits (`setWidth`). -/
def shift_right_arith {n : Nat} (value : BitVec n) (shift : Nat) : BitVec n :=
  ((value.signExtend (n + shift)).extractLsb (n - 1 + shift) shift).setWidth n

/-- Sail's `shift_bits_right_arith`. -/
def shift_bits_right_arith {n k : Nat} (value : BitVec n) (shift : BitVec k) : BitVec n :=
  shift_right_arith value shift.toNat

/-- Sail's `extend_value`. -/
def extend_value {k : Nat} (is_unsigned : Bool) (value : BitVec k) : BitVec 32 :=
  if is_unsigned then value.zeroExtend 32 else value.signExtend 32

/-- Sail's `jump_to`. Sail also asserts that bit 0 of the target is 0; it always is here (every
target is an even pc plus an even offset, or has bit 0 cleared). -/
def jump_to (m : Machine) (target : BitVec 32) : ExecutionResult × Machine :=
  if access target 1 == 1#1 && !currentlyEnabled m .Ext_Zca then
    (.Memory_Exception target .E_Fetch_Addr_Align, m)
  else (RETIRE_SUCCESS, set_next_pc m target)

/-- Sail's `execute_UTYPE`. -/
def execute_UTYPE (m : Machine) (imm : BitVec 20) (rd : regidx) (op : uop) : ExecutionResult × Machine :=
  let off : BitVec 32 := (imm ++ 0x000#12).signExtend 32
  let v := match op with
    | .LUI => off
    | .AUIPC => m.pc + off
  (RETIRE_SUCCESS, wX_bits m rd v)

/-- Sail's `execute_JAL`: the link is written only when the jump succeeds. -/
def execute_JAL (m : Machine) (imm : BitVec 21) (rd : regidx) : ExecutionResult × Machine :=
  let link_address := m.nextPC
  match jump_to m (m.pc + imm.signExtend 32) with
  | (.Retire_Success, m) => (.Retire_Success, wX_bits m rd link_address)
  | failure => failure

/-- Sail's `execute_JALR` (`update_elp_state` does nothing: Zicfilp is off). -/
def execute_JALR (m : Machine) (imm : BitVec 12) (rs1 : regidx) (rd : regidx) : ExecutionResult × Machine :=
  let link_address := m.nextPC
  let target := rX_bits m rs1 + imm.signExtend 32
  match jump_to m (updateSubrange target 0 0 0#1) with
  | (.Retire_Success, m) => (.Retire_Success, wX_bits m rd link_address)
  | failure => failure

/-- Sail's `execute_BTYPE`. -/
def execute_BTYPE (m : Machine) (imm : BitVec 13) (rs2 : regidx) (rs1 : regidx) (op : bop) :
    ExecutionResult × Machine :=
  let a := rX_bits m rs1
  let b := rX_bits m rs2
  let taken : Bool := match op with
    | .BEQ => a == b
    | .BNE => a != b
    | .BLT => decide (a.toInt < b.toInt)
    | .BGE => decide (a.toInt ≥ b.toInt)
    | .BLTU => decide (a.toNat < b.toNat)
    | .BGEU => decide (a.toNat ≥ b.toNat)
  if taken then jump_to m (m.pc + imm.signExtend 32) else (RETIRE_SUCCESS, m)

/-- Sail's `execute_ITYPE`. -/
def execute_ITYPE (m : Machine) (imm : BitVec 12) (rs1 : regidx) (rd : regidx) (op : iop) :
    ExecutionResult × Machine :=
  let immext : BitVec 32 := imm.signExtend 32
  let a := rX_bits m rs1
  let v := match op with
    | .ADDI => a + immext
    | .SLTI => (bool_to_bits (decide (a.toInt < immext.toInt))).zeroExtend 32
    | .SLTIU => (bool_to_bits (decide (a.toNat < immext.toNat))).zeroExtend 32
    | .ANDI => a &&& immext
    | .ORI => a ||| immext
    | .XORI => a ^^^ immext
  (RETIRE_SUCCESS, wX_bits m rd v)

/-- Sail's `execute_SHIFTIOP` (the shift amount's low 5 bits). -/
def execute_SHIFTIOP (m : Machine) (shamt : BitVec 6) (rs1 : regidx) (rd : regidx) (op : sop) :
    ExecutionResult × Machine :=
  let shamt : BitVec 5 := shamt.extractLsb 4 0
  let a := rX_bits m rs1
  let v := match op with
    | .SLLI => a <<< shamt
    | .SRLI => a >>> shamt
    | .SRAI => shift_bits_right_arith a shamt
  (RETIRE_SUCCESS, wX_bits m rd v)

/-- Sail's `execute_RTYPE` (shifts by the low 5 bits of rs2). -/
def execute_RTYPE (m : Machine) (rs2 : regidx) (rs1 : regidx) (rd : regidx) (op : rop) :
    ExecutionResult × Machine :=
  let a := rX_bits m rs1
  let b := rX_bits m rs2
  let v := match op with
    | .ADD => a + b
    | .SLT => (bool_to_bits (decide (a.toInt < b.toInt))).zeroExtend 32
    | .SLTU => (bool_to_bits (decide (a.toNat < b.toNat))).zeroExtend 32
    | .AND => a &&& b
    | .OR => a ||| b
    | .XOR => a ^^^ b
    | .SLL => a <<< (b.extractLsb 4 0)
    | .SRL => a >>> (b.extractLsb 4 0)
    | .SUB => a - b
    | .SRA => shift_bits_right_arith a (b.extractLsb 4 0)
  (RETIRE_SUCCESS, wX_bits m rd v)

/-- Sail's `execute_LOAD`. -/
def execute_LOAD (m : Machine) (imm : BitVec 12) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) (width : Nat) :
    ExecutionResult × Machine :=
  let offset : BitVec 32 := imm.signExtend 32
  match vmem_read m rs1 offset width .Read with
  | .Ok data => (RETIRE_SUCCESS, wX_bits m rd (extend_value is_unsigned data))
  | .Err e => (e, m)

/-- Sail's `execute_STORE`: the low `width` bytes of rs2. -/
def execute_STORE (m : Machine) (imm : BitVec 12) (rs2 : regidx) (rs1 : regidx) (width : Nat) :
    ExecutionResult × Machine :=
  let offset : BitVec 32 := imm.signExtend 32
  let data : BitVec (8 * width) := ((rX_bits m rs2).extractLsb (width * 8 - 1) 0).setWidth (8 * width)
  match vmem_write m rs1 offset width data .Write with
  | (.Ok _, m) => (RETIRE_SUCCESS, m)
  | (.Err e, m) => (e, m)

/-- Sail's `execute_MUL`: the product of the two (signed or unsigned) integers, 64 bits, then the
high or the low half. -/
def execute_MUL (m : Machine) (rs2 : regidx) (rs1 : regidx) (rd : regidx) (mul_op : mul_op) :
    ExecutionResult × Machine :=
  let rs1_bits := rX_bits m rs1
  let rs2_bits := rX_bits m rs2
  let rs1_int : Int := if mul_op.signed_rs1 then rs1_bits.toInt else rs1_bits.toNat
  let rs2_int : Int := if mul_op.signed_rs2 then rs2_bits.toInt else rs2_bits.toNat
  let result_wide := to_bits_truncate 64 (rs1_int * rs2_int)
  (RETIRE_SUCCESS,
    wX_bits m rd (if mul_op.high then result_wide.extractLsb 63 32 else result_wide.extractLsb 31 0))

/-- Sail's `execute_DIV`: truncating division; division by zero gives -1; the signed overflow
(-2^31 / -1) gives -2^31. -/
def execute_DIV (m : Machine) (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) :
    ExecutionResult × Machine :=
  let rs1_bits := rX_bits m rs1
  let rs2_bits := rX_bits m rs2
  let rs1_int : Int := if is_unsigned then rs1_bits.toNat else rs1_bits.toInt
  let rs2_int : Int := if is_unsigned then rs2_bits.toNat else rs2_bits.toInt
  let quotient : Int := if rs2_int == 0 then -1 else Int.tdiv rs1_int rs2_int
  let quotient : Int := if !is_unsigned && quotient ≥ 2 ^ 31 then -(2 ^ 31) else quotient
  (RETIRE_SUCCESS, wX_bits m rd (to_bits_truncate 32 quotient))

/-- Sail's `execute_REM`: the remainder of truncating division; by zero, the dividend. -/
def execute_REM (m : Machine) (rs2 : regidx) (rs1 : regidx) (rd : regidx) (is_unsigned : Bool) :
    ExecutionResult × Machine :=
  let rs1_bits := rX_bits m rs1
  let rs2_bits := rX_bits m rs2
  let rs1_int : Int := if is_unsigned then rs1_bits.toNat else rs1_bits.toInt
  let rs2_int : Int := if is_unsigned then rs2_bits.toNat else rs2_bits.toInt
  let remainder : Int := if rs2_int == 0 then rs1_int else Int.tmod rs1_int rs2_int
  (RETIRE_SUCCESS, wX_bits m rd (to_bits_truncate 32 remainder))

/-- Sail's `execute_FENCE`: no effect on this sequential model (the barriers are no-ops, and
`is_fiom_active` is false: FIOM is 0 in `menvcfg` and `senvcfg`). -/
def execute_FENCE (m : Machine) (_pred _succ : BitVec 4) : ExecutionResult × Machine := (RETIRE_SUCCESS, m)

/-- Sail's `execute_FENCE_TSO`. -/
def execute_FENCE_TSO (m : Machine) : ExecutionResult × Machine := (RETIRE_SUCCESS, m)

/-- Sail's `execute_FENCE_RESERVED`. -/
def execute_FENCE_RESERVED (_fm _pred _succ : BitVec 4) (_rs _rd : regidx) : ExecutionResult := RETIRE_SUCCESS

/-- Sail's `execute_FENCEI_RESERVED`. -/
def execute_FENCEI_RESERVED (_imm : BitVec 12) (_rs _rd : regidx) : ExecutionResult := RETIRE_SUCCESS

/-- Sail's `execute_FENCEI` (no instruction cache to flush). -/
def execute_FENCEI : ExecutionResult := RETIRE_SUCCESS

/-- Sail's `execute_ECALL`: a trap whose cause depends on the privilege. -/
def execute_ECALL (m : Machine) : ExecutionResult × Machine :=
  let trap : ExceptionType := match m.priv with
    | .user => .E_U_EnvCall
    | .supervisor => .E_S_EnvCall
    | .machine => .E_M_EnvCall
  (.Trap m.priv (.CTL_TRAP { trap := trap, excinfo := none }) m.pc, m)

/-- Sail's `execute_MRET`. -/
def execute_MRET (m : Machine) : ExecutionResult × Machine :=
  if m.priv != .machine then (.Illegal_Instruction, m)
  else
    let (pc, m) := exception_handler m m.priv .CTL_MRET m.pc
    (RETIRE_SUCCESS, set_next_pc m pc)

/-- Sail's `execute_SRET`: illegal here (S is off). -/
def execute_SRET (m : Machine) : ExecutionResult × Machine :=
  let sret_illegal : Bool := match m.priv with
    | .user => true
    | .supervisor => !currentlyEnabled m .Ext_S || _get_Mstatus_TSR m.csr.mstatus == 1#1
    | .machine => !currentlyEnabled m .Ext_S
  if sret_illegal then (.Illegal_Instruction, m)
  else
    let (pc, m) := exception_handler m m.priv .CTL_SRET m.pc
    (RETIRE_SUCCESS, set_next_pc m pc)

/-- Sail's `execute_EBREAK`. -/
def execute_EBREAK (m : Machine) : ExecutionResult × Machine :=
  (.Memory_Exception m.pc .E_Breakpoint, m)

/-- Sail's `execute_WFI`. -/
def execute_WFI (m : Machine) : ExecutionResult × Machine :=
  match m.priv with
  | .machine => (.Enter_Wait .WAIT_WFI, m)
  | .supervisor =>
    if _get_Mstatus_TW m.csr.mstatus == 1#1 then (.Illegal_Instruction, m) else (.Enter_Wait .WAIT_WFI, m)
  | .user => (.Illegal_Instruction, m)

/-- Sail's `doCSR` (`ext_check_CSR` is always true here, and every write is `Ok`). -/
def doCSR (m : Machine) (csr : BitVec 12) (rs1_val : BitVec 32) (rd : regidx) (op : csrop) (is_CSR_Write : Bool) :
    ExecutionResult × Machine :=
  if !check_CSR m csr m.priv is_CSR_Write then (.Illegal_Instruction, m)
  else
    let is_CSR_Read := !(op == .CSRRW && rd == 0#5)
    let csr_val := if is_CSR_Read then read_CSR m csr else 0#32
    if is_CSR_Write then
      let new_val := match op with
        | .CSRRW => rs1_val
        | .CSRRS => csr_val ||| rs1_val
        | .CSRRC => csr_val &&& ~~~rs1_val
      let (_final_val, m) := write_CSR m csr new_val
      (RETIRE_SUCCESS, wX_bits m rd csr_val)
    else (RETIRE_SUCCESS, wX_bits m rd csr_val)

/-- Sail's `execute_CSRReg`: a write unless CSRRS/CSRRC with rs1 = x0. -/
def execute_CSRReg (m : Machine) (csr : BitVec 12) (rs1 : regidx) (rd : regidx) (op : csrop) :
    ExecutionResult × Machine :=
  doCSR m csr (rX_bits m rs1) rd op (op == .CSRRW || rs1 != 0#5)

/-- Sail's `execute_CSRImm`: a write unless CSRRSI/CSRRCI with a zero immediate. -/
def execute_CSRImm (m : Machine) (csr : BitVec 12) (imm : BitVec 5) (rd : regidx) (op : csrop) :
    ExecutionResult × Machine :=
  doCSR m csr (imm.zeroExtend 32) rd op (op == .CSRRW || imm != 0#5)

/-! ## The compressed instructions (Sail's `execute_C_*`) -/

/-- Sail's `creg2reg_idx`: the compressed register `i` is x(8 + i). -/
def creg2reg_idx (i : cregidx) : regidx := (1#1 ++ i).zeroExtend 5

/-- Sail's `zreg`, `ra` and `sp`: x0, x1, x2. -/
def zreg : regidx := 0#5
def ra : regidx := 1#5
def sp : regidx := 2#5

/-- Sail's `execute_C_NOP`. -/
def execute_C_NOP (_imm : BitVec 6) : ExecutionResult := RETIRE_SUCCESS

/-- Sail's `execute_C_ADDI4SPN`. -/
def execute_C_ADDI4SPN (m : Machine) (rdc : cregidx) (nzimm : BitVec 8) : ExecutionResult × Machine :=
  let imm : BitVec 12 := 0b00#2 ++ (nzimm ++ 0b00#2)
  let rd := creg2reg_idx rdc
  execute_ITYPE m imm sp rd .ADDI

/-- Sail's `execute_C_LW`. -/
def execute_C_LW (m : Machine) (uimm : BitVec 5) (rsc rdc : cregidx) : ExecutionResult × Machine :=
  let imm : BitVec 12 := (uimm ++ 0b00#2).zeroExtend 12
  let rd := creg2reg_idx rdc
  let rs := creg2reg_idx rsc
  execute_LOAD m imm rs rd false 4

/-- Sail's `execute_C_SW`. -/
def execute_C_SW (m : Machine) (uimm : BitVec 5) (rsc1 rsc2 : cregidx) : ExecutionResult × Machine :=
  let imm : BitVec 12 := (uimm ++ 0b00#2).zeroExtend 12
  let rs1 := creg2reg_idx rsc1
  let rs2 := creg2reg_idx rsc2
  execute_STORE m imm rs2 rs1 4

/-- Sail's `execute_C_ADDI`. -/
def execute_C_ADDI (m : Machine) (imm : BitVec 6) (rsd : regidx) : ExecutionResult × Machine :=
  execute_ITYPE m (imm.signExtend 12) rsd rsd .ADDI

/-- Sail's `execute_C_JAL` (RV32 only). -/
def execute_C_JAL (m : Machine) (imm : BitVec 11) : ExecutionResult × Machine :=
  execute_JAL m ((imm ++ 0#1).signExtend 21) ra

/-- Sail's `execute_C_LI`. -/
def execute_C_LI (m : Machine) (imm : BitVec 6) (rd : regidx) : ExecutionResult × Machine :=
  execute_ITYPE m (imm.signExtend 12) zreg rd .ADDI

/-- Sail's `execute_C_ADDI16SP`. -/
def execute_C_ADDI16SP (m : Machine) (imm : BitVec 6) : ExecutionResult × Machine :=
  execute_ITYPE m ((imm ++ 0x0#4).signExtend 12) sp sp .ADDI

/-- Sail's `execute_C_LUI`. -/
def execute_C_LUI (m : Machine) (imm : BitVec 6) (rd : regidx) : ExecutionResult × Machine :=
  execute_UTYPE m (imm.signExtend 20) rd .LUI

/-- Sail's `execute_C_SRLI`. -/
def execute_C_SRLI (m : Machine) (shamt : BitVec 6) (rsd : cregidx) : ExecutionResult × Machine :=
  execute_SHIFTIOP m shamt (creg2reg_idx rsd) (creg2reg_idx rsd) .SRLI

/-- Sail's `execute_C_SRAI`. -/
def execute_C_SRAI (m : Machine) (shamt : BitVec 6) (rsd : cregidx) : ExecutionResult × Machine :=
  execute_SHIFTIOP m shamt (creg2reg_idx rsd) (creg2reg_idx rsd) .SRAI

/-- Sail's `execute_C_ANDI`. -/
def execute_C_ANDI (m : Machine) (imm : BitVec 6) (rsd : cregidx) : ExecutionResult × Machine :=
  execute_ITYPE m (imm.signExtend 12) (creg2reg_idx rsd) (creg2reg_idx rsd) .ANDI

/-- Sail's `execute_C_SUB`. -/
def execute_C_SUB (m : Machine) (rsd rs2 : cregidx) : ExecutionResult × Machine :=
  execute_RTYPE m (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .SUB

/-- Sail's `execute_C_XOR`. -/
def execute_C_XOR (m : Machine) (rsd rs2 : cregidx) : ExecutionResult × Machine :=
  execute_RTYPE m (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .XOR

/-- Sail's `execute_C_OR`. -/
def execute_C_OR (m : Machine) (rsd rs2 : cregidx) : ExecutionResult × Machine :=
  execute_RTYPE m (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .OR

/-- Sail's `execute_C_AND`. -/
def execute_C_AND (m : Machine) (rsd rs2 : cregidx) : ExecutionResult × Machine :=
  execute_RTYPE m (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .AND

/-- Sail's `execute_C_J`. -/
def execute_C_J (m : Machine) (imm : BitVec 11) : ExecutionResult × Machine :=
  execute_JAL m ((imm ++ 0#1).signExtend 21) zreg

/-- Sail's `execute_C_BEQZ`. -/
def execute_C_BEQZ (m : Machine) (imm : BitVec 8) (rs : cregidx) : ExecutionResult × Machine :=
  execute_BTYPE m ((imm ++ 0#1).signExtend 13) zreg (creg2reg_idx rs) .BEQ

/-- Sail's `execute_C_BNEZ`. -/
def execute_C_BNEZ (m : Machine) (imm : BitVec 8) (rs : cregidx) : ExecutionResult × Machine :=
  execute_BTYPE m ((imm ++ 0#1).signExtend 13) zreg (creg2reg_idx rs) .BNE

/-- Sail's `execute_C_SLLI`. -/
def execute_C_SLLI (m : Machine) (shamt : BitVec 6) (rsd : regidx) : ExecutionResult × Machine :=
  execute_SHIFTIOP m shamt rsd rsd .SLLI

/-- Sail's `execute_C_LWSP`. -/
def execute_C_LWSP (m : Machine) (uimm : BitVec 6) (rd : regidx) : ExecutionResult × Machine :=
  let imm : BitVec 12 := (uimm ++ 0b00#2).zeroExtend 12
  execute_LOAD m imm sp rd false 4

/-- Sail's `execute_C_SWSP`. -/
def execute_C_SWSP (m : Machine) (uimm : BitVec 6) (rs2 : regidx) : ExecutionResult × Machine :=
  let imm : BitVec 12 := (uimm ++ 0b00#2).zeroExtend 12
  execute_STORE m imm rs2 sp 4

/-- Sail's `execute_C_JR`. -/
def execute_C_JR (m : Machine) (rs1 : regidx) : ExecutionResult × Machine :=
  execute_JALR m 0#12 rs1 zreg

/-- Sail's `execute_C_JALR`. -/
def execute_C_JALR (m : Machine) (rs1 : regidx) : ExecutionResult × Machine :=
  execute_JALR m 0#12 rs1 ra

/-- Sail's `execute_C_MV`. -/
def execute_C_MV (m : Machine) (rd rs2 : regidx) : ExecutionResult × Machine :=
  execute_RTYPE m rs2 zreg rd .ADD

/-- Sail's `execute_C_EBREAK`. -/
def execute_C_EBREAK (m : Machine) : ExecutionResult × Machine :=
  execute_EBREAK m

/-- Sail's `execute_C_ADD`. -/
def execute_C_ADD (m : Machine) (rsd rs2 : regidx) : ExecutionResult × Machine :=
  execute_RTYPE m rs2 rsd rsd .ADD

/-- Sail's `execute`, written by hand (M2.1): the cross-check of `Exec.lean`'s `execute` since G5a.
`C_UNSUPPORTED` never reaches it (no decoder returns it). -/
def execute_hand (m : Machine) (i : Instr) : ExecutionResult × Machine :=
  match i with
  | .UTYPE imm rd op => execute_UTYPE m imm rd op
  | .JAL imm rd => execute_JAL m imm rd
  | .BTYPE imm rs2 rs1 op => execute_BTYPE m imm rs2 rs1 op
  | .ITYPE imm rs1 rd op => execute_ITYPE m imm rs1 rd op
  | .SHIFTIOP shamt rs1 rd op => execute_SHIFTIOP m shamt rs1 rd op
  | .RTYPE rs2 rs1 rd op => execute_RTYPE m rs2 rs1 rd op
  | .LOAD imm rs1 rd is_unsigned width => execute_LOAD m imm rs1 rd is_unsigned width
  | .STORE imm rs2 rs1 width => execute_STORE m imm rs2 rs1 width
  | .FENCE pred succ => execute_FENCE m pred succ
  | .FENCE_TSO => execute_FENCE_TSO m
  | .ECALL => execute_ECALL m
  | .MRET => execute_MRET m
  | .SRET => execute_SRET m
  | .EBREAK => execute_EBREAK m
  | .WFI => execute_WFI m
  | .FENCE_RESERVED fm pred succ rs rd => (execute_FENCE_RESERVED fm pred succ rs rd, m)
  | .FENCEI_RESERVED imm rs rd => (execute_FENCEI_RESERVED imm rs rd, m)
  | .JALR imm rs1 rd => execute_JALR m imm rs1 rd
  | .MUL rs2 rs1 rd op => execute_MUL m rs2 rs1 rd op
  | .DIV rs2 rs1 rd is_unsigned => execute_DIV m rs2 rs1 rd is_unsigned
  | .REM rs2 rs1 rd is_unsigned => execute_REM m rs2 rs1 rd is_unsigned
  | .CSRReg csr rs1 rd op => execute_CSRReg m csr rs1 rd op
  | .CSRImm csr imm rd op => execute_CSRImm m csr imm rd op
  | .FENCEI => (execute_FENCEI, m)
  | .ILLEGAL _ => (.Illegal_Instruction, m)
  | .C_ILLEGAL _ => (.Illegal_Instruction, m)
  | .C_NOP imm => (execute_C_NOP imm, m)
  | .C_ADDI4SPN rdc nzimm => execute_C_ADDI4SPN m rdc nzimm
  | .C_LW uimm rsc rdc => execute_C_LW m uimm rsc rdc
  | .C_SW uimm rsc1 rsc2 => execute_C_SW m uimm rsc1 rsc2
  | .C_ADDI imm rsd => execute_C_ADDI m imm rsd
  | .C_JAL imm => execute_C_JAL m imm
  | .C_LI imm rd => execute_C_LI m imm rd
  | .C_ADDI16SP imm => execute_C_ADDI16SP m imm
  | .C_LUI imm rd => execute_C_LUI m imm rd
  | .C_SRLI shamt rsd => execute_C_SRLI m shamt rsd
  | .C_SRAI shamt rsd => execute_C_SRAI m shamt rsd
  | .C_ANDI imm rsd => execute_C_ANDI m imm rsd
  | .C_SUB rsd rs2 => execute_C_SUB m rsd rs2
  | .C_XOR rsd rs2 => execute_C_XOR m rsd rs2
  | .C_OR rsd rs2 => execute_C_OR m rsd rs2
  | .C_AND rsd rs2 => execute_C_AND m rsd rs2
  | .C_J imm => execute_C_J m imm
  | .C_BEQZ imm rs => execute_C_BEQZ m imm rs
  | .C_BNEZ imm rs => execute_C_BNEZ m imm rs
  | .C_SLLI shamt rsd => execute_C_SLLI m shamt rsd
  | .C_LWSP uimm rd => execute_C_LWSP m uimm rd
  | .C_SWSP uimm rs2 => execute_C_SWSP m uimm rs2
  | .C_JR rs1 => execute_C_JR m rs1
  | .C_JALR rs1 => execute_C_JALR m rs1
  | .C_MV rd rs2 => execute_C_MV m rd rs2
  | .C_EBREAK => execute_C_EBREAK m
  | .C_ADD rsd rs2 => execute_C_ADD m rsd rs2
  | .C_UNSUPPORTED _ => (.Illegal_Instruction, m)

/-! ## The base instruction of a compressed one -/

/-- The compressed instructions: Sail's RV32 C constructors (`C_UNSUPPORTED` is not one). -/
def isC : Instr → Bool
  | .C_ILLEGAL .. | .C_NOP .. | .C_ADDI4SPN .. | .C_LW .. | .C_SW .. | .C_ADDI .. | .C_JAL .. | .C_LI ..
  | .C_ADDI16SP .. | .C_LUI .. | .C_SRLI .. | .C_SRAI .. | .C_ANDI .. | .C_SUB .. | .C_XOR .. | .C_OR ..
  | .C_AND .. | .C_J .. | .C_BEQZ .. | .C_BNEZ .. | .C_SLLI .. | .C_LWSP .. | .C_SWSP .. | .C_JR ..
  | .C_JALR .. | .C_MV .. | .C_EBREAK | .C_ADD .. => true
  | _ => false

/-- The base instruction a compressed one executes as: the call in its `execute_C_*`, with the
same fields (identity on every other instruction). `C_NOP` and `C_ILLEGAL` call no base function;
their images (`FENCEI`, `ILLEGAL`) have the same `execute`, the constants `RETIRE_SUCCESS` and
`Illegal_Instruction`, in Sail and here. So `expandC` is an equality of `execute`
(`execute_hand_expandC`; `Exec.lean`: `execute_expandC`), not a claim about the meaning of an encoding. -/
def expandC : Instr → Instr
  | .C_NOP _ => .FENCEI
  | .C_ADDI4SPN rdc nzimm => .ITYPE (0b00#2 ++ (nzimm ++ 0b00#2)) sp (creg2reg_idx rdc) .ADDI
  | .C_LW uimm rsc rdc => .LOAD ((uimm ++ 0b00#2).zeroExtend 12) (creg2reg_idx rsc) (creg2reg_idx rdc) false 4
  | .C_SW uimm rsc1 rsc2 => .STORE ((uimm ++ 0b00#2).zeroExtend 12) (creg2reg_idx rsc2) (creg2reg_idx rsc1) 4
  | .C_ADDI imm rsd => .ITYPE (imm.signExtend 12) rsd rsd .ADDI
  | .C_JAL imm => .JAL ((imm ++ 0#1).signExtend 21) ra
  | .C_LI imm rd => .ITYPE (imm.signExtend 12) zreg rd .ADDI
  | .C_ADDI16SP imm => .ITYPE ((imm ++ 0x0#4).signExtend 12) sp sp .ADDI
  | .C_LUI imm rd => .UTYPE (imm.signExtend 20) rd .LUI
  | .C_SRLI shamt rsd => .SHIFTIOP shamt (creg2reg_idx rsd) (creg2reg_idx rsd) .SRLI
  | .C_SRAI shamt rsd => .SHIFTIOP shamt (creg2reg_idx rsd) (creg2reg_idx rsd) .SRAI
  | .C_ANDI imm rsd => .ITYPE (imm.signExtend 12) (creg2reg_idx rsd) (creg2reg_idx rsd) .ANDI
  | .C_SUB rsd rs2 => .RTYPE (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .SUB
  | .C_XOR rsd rs2 => .RTYPE (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .XOR
  | .C_OR rsd rs2 => .RTYPE (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .OR
  | .C_AND rsd rs2 => .RTYPE (creg2reg_idx rs2) (creg2reg_idx rsd) (creg2reg_idx rsd) .AND
  | .C_J imm => .JAL ((imm ++ 0#1).signExtend 21) zreg
  | .C_BEQZ imm rs => .BTYPE ((imm ++ 0#1).signExtend 13) zreg (creg2reg_idx rs) .BEQ
  | .C_BNEZ imm rs => .BTYPE ((imm ++ 0#1).signExtend 13) zreg (creg2reg_idx rs) .BNE
  | .C_SLLI shamt rsd => .SHIFTIOP shamt rsd rsd .SLLI
  | .C_LWSP uimm rd => .LOAD ((uimm ++ 0b00#2).zeroExtend 12) sp rd false 4
  | .C_SWSP uimm rs2 => .STORE ((uimm ++ 0b00#2).zeroExtend 12) rs2 sp 4
  | .C_JR rs1 => .JALR 0#12 rs1 zreg
  | .C_JALR rs1 => .JALR 0#12 rs1 ra
  | .C_MV rd rs2 => .RTYPE rs2 zreg rd .ADD
  | .C_EBREAK => .EBREAK
  | .C_ADD rsd rs2 => .RTYPE rs2 rsd rsd .ADD
  | .C_ILLEGAL h => .ILLEGAL (h.zeroExtend 32)
  | i => i

/-- A compressed instruction executes as its base instruction (every instruction, every machine; the
hand-written bodies). -/
theorem execute_hand_expandC (m : Machine) (i : Instr) : execute_hand m i = execute_hand m (expandC i) := by
  cases i <;> rfl

end LIFTRV32Sail.RV32_Arch_Model
