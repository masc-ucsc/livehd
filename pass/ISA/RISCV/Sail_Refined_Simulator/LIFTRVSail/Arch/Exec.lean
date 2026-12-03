/- This file is distributed under the BSD 3-Clause License. See LICENSE for details. -/
/-
# LIFT route 1, `Arch`: the instructions

One function per Sail `execute_*` (`InstsEnd.lean`, `ZicsrInsts.lean`), with Sail's name, its
arguments in Sail's order, and its case structure. Each takes the machine and returns Sail's
`ExecutionResult` with the new machine. `execute` dispatches on the instruction, as Sail's
`execute` does.

The integer arithmetic of M (MUL, MULH*, DIV, REM) is Sail's: on `Int`, then truncated to bits
(`to_bits_truncate`). Signed comparisons are Sail's too: on `BitVec.toInt`.
-/
import LIFTRVSail.Arch.Trap
import LIFTRVSail.Arch.Decode

namespace LIFTRVSail.Arch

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

/-- Sail's `execute`. `C_UNSUPPORTED` never reaches it (`run_hart_active` stops before). -/
def execute (m : Machine) (i : Instr) : ExecutionResult × Machine :=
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
  | .C_UNSUPPORTED _ => (.Illegal_Instruction, m)

end LIFTRVSail.Arch
